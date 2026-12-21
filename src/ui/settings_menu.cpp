// PC settings (issue #69), see settings_menu.h. Full screen and opaque, so the game's menu behind
// it does not show through. Every row is a set of buttons (the value in gold) or a -/+ stepper, so
// the pad works it with the D-pad and A alone. Keyboard: arrows, Enter, Esc, Q/E for the tabs;
// pad: D-pad or left stick, A, B, LB/RB, Back; mouse: click.

#include "settings_menu.h"
#include "game_window.h"
#include "imgui_menu.h"
#include <gpu/video.h>
#include <patches/gta4_controls.h>
#include <user/config.h>
#include <os/logger.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

namespace
{
    std::atomic<bool> g_open{ false };

    enum Tab { kGraphics, kKeymap, kMouse, kExtras, kTabCount };
    constexpr const char* kTabNames[] = { "Graphics", "Keymap", "Mouse & gyro", "Extras" };
    int g_tab = kGraphics;
    std::atomic<int> g_selectTab{ -1 }; // a tab to switch to (LB/RB, Q/E, ShowTab)

    std::atomic<bool> g_windowPending{ false };
    std::atomic<bool> g_savePending{ false };

    int64_t NowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // Layout, in text heights.
    float Em() { return ImGui::GetFontSize(); }

    void RowLabel(const char* label)
    {
        ImGui::AlignTextToFramePadding();
        const char* id = strstr(label, "##"); // "##..." only tells rows with the same text apart
        ImGui::TextUnformatted(label, id);
        ImGui::SameLine(Em() * 12.0f);
    }

    void Note(const char* note)
    {
        if (note == nullptr)
            return;
        ImGui::SameLine();
        ImGui::TextDisabled("%s", note);
    }

    // A row of buttons, one per value, the current one in gold. True when the player picked one.
    bool Choice(const char* label, int* index, const char* const* names, int count, const char* note = nullptr)
    {
        RowLabel(label);
        float width = Em() * 4.0f;
        for (int i = 0; i < count; i++)
            width = std::max(width, ImGui::CalcTextSize(names[i]).x + ImGui::GetStyle().FramePadding.x * 2.0f);
        bool changed = false;
        ImGui::PushID(label);
        for (int i = 0; i < count; i++)
        {
            if (i != 0)
                ImGui::SameLine();
            const bool selected = i == *index;
            if (selected)
            {
                ImGui::PushStyleColor(ImGuiCol_Button, ImGuiMenu::Gold(0.55f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGuiMenu::Gold(0.7f));
            }
            ImGui::PushID(i);
            if (ImGui::Button(names[i], ImVec2(width, 0.0f)) && !selected)
            {
                *index = i;
                changed = true;
            }
            ImGui::PopID();
            if (selected)
                ImGui::PopStyleColor(2);
        }
        ImGui::PopID();
        Note(note);
        return changed;
    }

    bool Toggle(const char* label, bool* value, const char* note = nullptr)
    {
        static constexpr const char* names[] = { "Off", "On" };
        int index = *value ? 1 : 0;
        if (!Choice(label, &index, names, 2, note))
            return false;
        *value = index == 1;
        return true;
    }

    // - value + in steps; true when the value changed.
    bool Stepper(const char* label, float* value, float min, float max, float step, const char* format, const char* note = nullptr)
    {
        RowLabel(label);
        ImGui::PushID(label);
        const float button = Em() * 2.2f;
        float v = *value;
        ImGui::BeginDisabled(v <= min);
        if (ImGui::Button("-", ImVec2(button, 0.0f)))
            v = std::max(min, std::round((v - step) / step) * step);
        ImGui::EndDisabled();
        ImGui::SameLine();
        char text[32];
        snprintf(text, sizeof(text), format, *value);
        const float textWidth = Em() * 3.5f;
        const float x = ImGui::GetCursorPosX();
        ImGui::SetCursorPosX(x + (textWidth - ImGui::CalcTextSize(text).x) * 0.5f);
        ImGui::TextUnformatted(text);
        ImGui::SameLine(x + textWidth);
        ImGui::BeginDisabled(v >= max);
        if (ImGui::Button("+", ImVec2(button, 0.0f)))
            v = std::min(max, std::round((v + step) / step) * step);
        ImGui::EndDisabled();
        ImGui::PopID();
        Note(note);
        if (v == *value)
            return false;
        *value = v;
        return true;
    }

    template<typename T, size_t N>
    int Nearest(const T (&values)[N], double value)
    {
        int best = 0;
        for (int i = 1; i < int(N); i++)
            if (std::fabs(double(values[i]) - value) < std::fabs(double(values[best]) - value))
                best = i;
        return best;
    }

    // Graphics

    // Render resolutions (host images of the game's 1280x720 EDRAM, see XenosBridge). Offered when
    // they fit the screen in pixels (not DPI-scaled screen coordinates), plus 720p always and the
    // one from the configuration (the screen may have been larger when it was set).
    struct Resolution { int width, height; float scale; const char* name; };
    constexpr Resolution kResolutions[] =
    {
        { 1280, 720,  1.0f, "1280x720" },
        { 1920, 1080, 1.5f, "1920x1080" },
        { 2560, 1440, 2.0f, "2560x1440" },
        { 3840, 2160, 3.0f, "3840x2160" },
    };
    std::vector<const Resolution*> g_resolutions; // built by Draw when the window opens
    std::atomic<bool> g_buildResolutions{ true };

    void BuildResolutions()
    {
        int screenWidth = 0, screenHeight = 0;
        const bool haveScreen = GameWindow::GetDesktopSize(&screenWidth, &screenHeight);
        g_resolutions.clear();
        for (const Resolution& resolution : kResolutions)
        {
            const bool fits = !haveScreen || (resolution.width <= screenWidth && resolution.height <= screenHeight);
            const bool configured = std::fabs(resolution.scale - Config::ResolutionScale) < 0.001f;
            if (fits || resolution.scale == 1.0f || configured)
                g_resolutions.push_back(&resolution);
        }
    }

    void Changed(const char* what, const std::string& value)
    {
        LOGF_UTILITY("PC settings: {} -> {}", what, value);
        g_savePending = true;
    }

    void DrawGraphics()
    {
        ImGuiMenu::Heading("Display");
        {
            static constexpr const char* names[] = { "Fullscreen", "Windowed" };
            int index = Config::Fullscreen ? 0 : 1;
            if (Choice("Display mode", &index, names, 2))
            {
                Config::Fullscreen = index == 0;
                g_windowPending = true;
                Changed("display mode", names[index]);
            }
        }
        {
            std::vector<const char*> names;
            int index = 0;
            for (size_t i = 0; i < g_resolutions.size(); i++)
            {
                names.push_back(g_resolutions[i]->name);
                if (std::fabs(g_resolutions[i]->scale - Config::ResolutionScale) < 0.001f)
                    index = int(i);
            }
            if (Choice("Render resolution", &index, names.data(), int(names.size())))
            {
                const float scale = g_resolutions[index]->scale;
                Config::ResolutionScale = scale;
                // Also resizes a windowed window to the new render resolution (GameWindow).
                Video::RequestResolutionScale(scale);
                Changed("render resolution", names[index]);
            }
        }
        {
            static constexpr const char* names[] = { "Keep 16:9", "Stretch" };
            int index = Config::AspectRatio == EAspectRatio::Stretch ? 1 : 0;
            if (Choice("Aspect ratio", &index, names, 2))
            {
                Config::AspectRatio = index == 1 ? EAspectRatio::Stretch : EAspectRatio::Fit;
                g_needsResize = true;
                Changed("aspect ratio", names[index]);
            }
        }
        {
            static constexpr const char* names[] = { "Sharp", "Smooth" };
            int index = Config::SmoothScaling ? 1 : 0;
            if (Choice("Image scaling", &index, names, 2, "(when the image is resized to the window)"))
            {
                Config::SmoothScaling = index == 1;
                Changed("image scaling", names[index]);
            }
        }
        if (bool v = Config::VSync; Toggle("VSync", &v))
        {
            Config::VSync = v;
            Changed("vsync", v ? "on" : "off");
        }
        {
            // The game runs at most at the vblank rate (60 Hz), so there is nothing above 60 to offer.
            static constexpr int32_t fps[] = { 30, 60 };
            static constexpr const char* names[] = { "30", "60" };
            int index = Nearest(fps, Config::FPS);
            if (Choice("Frame limit", &index, names, 2))
            {
                Config::FPS = fps[index];
                Changed("frame limit", names[index]);
            }
        }
        if (bool v = Config::ShowFPS; Toggle("Show FPS", &v))
        {
            Config::ShowFPS = v;
            Changed("show fps", v ? "on" : "off");
        }

        ImGuiMenu::Heading("Quality");
        {
            // Off / GTA IV's own edge blend (the default) / temporal only / temporal on top of the
            // edge blend: the middle pair compares live (issue #47).
            static constexpr const char* names[] = { "Off", "Edges", "TAA", "TAA + edges" };
            int index = (Config::TemporalAA ? 2 : 0) + (Config::EdgeAntiAliasing ? 1 : 0);
            if (Choice("Anti-aliasing", &index, names, 4))
            {
                // Applied at the next swap (XenosBridge reads the config).
                Config::EdgeAntiAliasing = (index & 1) != 0;
                Config::TemporalAA = (index & 2) != 0;
                Changed("anti-aliasing", names[index]);
            }
        }
        {
            static constexpr uint32_t anisotropy[] = { 0, 2, 4, 8, 16 }; // 0: the filtering the game asks for
            static constexpr const char* names[] = { "Off", "2x", "4x", "8x", "16x" };
            int index = Nearest(anisotropy, Config::AnisotropicFiltering);
            if (Choice("Anisotropic filtering", &index, names, 5))
            {
                Config::AnisotropicFiltering = anisotropy[index];
                Changed("anisotropic filtering", names[index]);
            }
        }
        if (bool v = Config::ShadowFiltering; Toggle("Shadow filtering", &v, "(soft sun shadow edges)"))
        {
            Config::ShadowFiltering = v;
            Changed("shadow filtering", v ? "on" : "off");
        }

        ImGuiMenu::Heading("Menus");
        {
            static constexpr float scales[] = { 0.8f, 0.9f, 1.0f, 1.1f, 1.25f, 1.5f, 1.75f };
            static constexpr const char* names[] = { "80%", "90%", "100%", "110%", "125%", "150%", "175%" };
            int index = Nearest(scales, Config::MenuScale);
            if (Choice("Menu size", &index, names, int(std::size(names)), "(these menus; larger for small screens)"))
            {
                Config::MenuScale = scales[index];
                Changed("menu size", names[index]);
            }
        }
    }

    // Keymap

    struct Binding { int index; const char* name; ConfigDef<std::string>* def; };
    const Binding kBindings[] =
    {
        { -1, "Walk", &Config::Key_Walk },
        { -2, "VehAim", &Config::Key_VehAim },
#define GTA4_ACTION(index, name, kind, binding) { index, #name, &Config::Key_##name },
#include <patches/gta4_actions.inl>
#undef GTA4_ACTION
    };

    // The bindings that aren't game actions go with these: Walk (-1) on foot, VehAim (-2) in a vehicle.
    int GroupIndex(const Binding& binding)
    {
        return binding.index == -1 ? 1 : binding.index == -2 ? 38 : binding.index;
    }

    struct Group { const char* name; const char* prefix; bool (*contains)(int index); };
    const Group kGroups[] =
    {
        { "On foot", "", [](int i) { return i < 30; } },
        { "Melee", "Melee", [](int i) { return (i >= 59 && i <= 63) || i == 85; } },
        { "Vehicle", "Veh", [](int i) { return i >= 30 && i <= 54; } },
        { "Helicopter", "VehFly", [](int i) { return i >= 55 && i <= 58; } },
        { "Menus and phone", "", [](int i) { return i >= 64 && i <= 84; } },
    };

    // Names for the actions the words of their INPUT_* name don't explain (or name by pad button);
    // what the menu ones do is from the pause menu's prompts (map: Y legend, LT / RT zoom).
    constexpr std::pair<const char*, const char*> kNames[] = {
        { "NextCamera", "Change camera" }, { "Enter", "Enter vehicle" }, { "Attack", "Fire" },
        { "Attack2", "Fire (second)" }, { "NextTargetLeft", "Switch target left" },
        { "NextTargetRight", "Switch target right" }, { "MoveUp", "Move forward" }, { "MoveDown", "Move back" },
        { "PrevWeapon", "Previous weapon" }, { "Duck", "Crouch" }, { "PhoneTakeOut", "Take out phone" }, { "PhonePutAway", "Put phone away" },
        { "SniperZoomInAlt", "Sniper zoom in (second)" }, { "SniperZoomOutAlt", "Sniper zoom out (second)" },
        { "Cover", "Take cover" },
        { "VehMoveLeft", "Steer left" }, { "VehMoveRight", "Steer right" }, { "VehMoveUp", "Lean forward" },
        { "VehMoveDown", "Lean back" }, { "VehGunLeft", "Drive-by aim left" }, { "VehGunRight", "Drive-by aim right" },
        { "VehGunUp", "Drive-by aim up" }, { "VehGunDown", "Drive-by aim down" }, { "VehAttack", "Fire" },
        { "VehAttack2", "Fire (second)" }, { "VehAim", "Aim without firing" }, { "VehBrake", "Brake / reverse" },
        { "VehHeadlight", "Headlights" }, { "VehExit", "Exit vehicle" }, { "VehHandbrakeAlt", "Handbrake (second)" },
        { "VehNextRadio", "Next radio station" }, { "VehPrevRadio", "Previous radio station" },
        { "MeleeAttack2", "Attack 2" }, { "MeleeBlock", "Block / dodge" },
        { "MenuDown", "Down (menus, phone)" }, { "MenuUp", "Up (menus, phone)" }, { "MenuLeft", "Left (menus, phone)" },
        { "MenuRight", "Right (menus, phone)" }, { "MenuAccept", "Select / answer" }, { "MenuCancel", "Back / hang up" },
        { "MenuX", "Extra menu option" }, { "MenuY", "Map legend" }, { "MenuPrevTab", "Previous menu tab" },
        { "MenuNextTab", "Next menu tab" }, { "MenuLT", "Map zoom out" }, { "MenuRT", "Map zoom in" } };

    // kNames, else the words: "LookBehind" -> "Look behind", "MeleeAttack1" -> "Attack 1".
    std::string DisplayName(const char* name, const char* prefix)
    {
        for (const auto& [action, text] : kNames)
            if (strcmp(name, action) == 0)
                return text;
        std::string_view rest = name;
        if (rest.size() > strlen(prefix) && rest.rfind(prefix, 0) == 0)
            rest.remove_prefix(strlen(prefix));
        std::vector<std::string> words;
        for (size_t i = 0; i < rest.size(); i++)
        {
            const char c = rest[i];
            const char prev = i > 0 ? rest[i - 1] : 0;
            const bool upper = isupper(static_cast<unsigned char>(c)), digit = isdigit(static_cast<unsigned char>(c));
            const bool split = words.empty() || (upper && !isupper(static_cast<unsigned char>(prev))) || (digit && !isdigit(static_cast<unsigned char>(prev)));
            if (split)
                words.emplace_back();
            words.back() += c;
        }
        std::string out;
        for (size_t i = 0; i < words.size(); i++)
        {
            std::string word = words[i];
            const bool acronym = word.size() > 1 && std::all_of(word.begin(), word.end(), [](char c) { return isupper(static_cast<unsigned char>(c)); });
            if (i > 0 && !acronym)
                word[0] = char(tolower(static_cast<unsigned char>(word[0])));
            out += (i > 0 ? " " : "") + word;
        }
        return out;
    }

    // "Look behind (On foot)".
    std::string ActionText(const Binding& binding)
    {
        const int index = GroupIndex(binding);
        for (const Group& group : kGroups)
            if (group.contains(index))
                return fmt::format("{} ({})", DisplayName(binding.name, group.prefix), group.name);
        return binding.name;
    }

    std::vector<std::string> Tokens(const std::string& binding)
    {
        std::vector<std::string> tokens;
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
            if (!token.empty())
                tokens.push_back(token);
        }
        return tokens;
    }

    std::string Join(const std::vector<std::string>& tokens)
    {
        std::string out;
        for (const std::string& token : tokens)
            out += (out.empty() ? "" : ",") + token;
        return out;
    }

    const char* TokenText(const std::string& token)
    {
        static const std::pair<const char*, const char*> names[] = {
            { "Mouse1", "Left click" }, { "Mouse2", "Right click" }, { "Mouse3", "Middle click" },
            { "Mouse4", "Mouse back" }, { "Mouse5", "Mouse forward" }, { "WheelUp", "Wheel up" },
            { "WheelDown", "Wheel down" }, { "Comma", "," }, { "Period", "." } };
        for (const auto& [name, text] : names)
            if (SDL_strcasecmp(token.c_str(), name) == 0)
                return text;
        return token.c_str();
    }

    constexpr int kSlots = 4; // a binding holds up to four keys or buttons (gta4_actions.inl)

    // A key or button being assigned: set by Draw, completed by OnSDLEvent (the SDL thread).
    struct Capture
    {
        ConfigDef<std::string>* def = nullptr;
        int slot = 0;
        bool keyName = false;   // an SDL key name (CheatsMenuKey) instead of a scancode name, keys only
        int64_t startNs = 0;
        std::string result;     // the input, once pressed
    };
    std::mutex g_captureMutex;
    Capture g_capture;
    constexpr int64_t kCaptureTimeoutNs = 8'000'000'000;

    bool Capturing()
    {
        std::lock_guard lock(g_captureMutex);
        return g_capture.def != nullptr;
    }

    void StartCapture(ConfigDef<std::string>* def, int slot, bool keyName)
    {
        std::lock_guard lock(g_captureMutex);
        g_capture = Capture{ def, slot, keyName, NowNs(), {} };
    }

    void CancelCapture()
    {
        std::lock_guard lock(g_captureMutex);
        g_capture = Capture{};
    }

    void SetBinding(ConfigDef<std::string>* def, std::vector<std::string> tokens)
    {
        const std::string value = Join(tokens);
        GTA4Controls::SetBinding(def, value);
        Changed(def->Name.c_str(), value);
    }

    // When an assigned input is also bound to actions that can be active at the same time, the
    // game only acts on one of them: the settings menu asks first (DrawKeymap).
    enum Context { kOnFoot = 1, kInVehicle = 2, kPaused = 4 };
    int Contexts(int index)
    {
        if (index >= 79 && index <= 84)
            return kPaused;                         // menu X / Y / tabs / triggers: pause menu only
        if (index >= 64)
            return kOnFoot | kInVehicle | kPaused;  // menu arrows, accept, cancel: also the phone
        if (index == 21 || index == 22)
            return kOnFoot | kInVehicle;            // the phone
        if ((index >= 30 && index <= 58) || index == -2)
            return kInVehicle;                      // vehicle, VehAim (-2)
        return kOnFoot;                             // Walk (-1), on foot, melee
    }

    bool SameInput(const std::string& a, const std::string& b) { return SDL_strcasecmp(a.c_str(), b.c_str()) == 0; }

    bool Contains(const std::vector<std::string>& tokens, const std::string& input)
    {
        return std::any_of(tokens.begin(), tokens.end(), [&](const std::string& token) { return SameInput(token, input); });
    }

    const Binding* FindBinding(const ConfigDef<std::string>* def)
    {
        for (const Binding& binding : kBindings)
            if (binding.def == def)
                return &binding;
        return nullptr;
    }

    // Other bindings with `input` that clash with `binding`: the ones that share a key by default
    // (Fire and Attack 1, Up and Take out phone, ...) are meant to, like on the pad.
    std::vector<const Binding*> Clashes(const Binding& binding, const std::string& input)
    {
        std::vector<const Binding*> clashes;
        const std::vector<std::string> defaults = Tokens(binding.def->DefaultValue);
        for (const Binding& other : kBindings)
        {
            if (&other == &binding || (Contexts(other.index) & Contexts(binding.index)) == 0 || !Contains(Tokens(other.def->Value), input))
                continue;
            const std::vector<std::string> otherDefaults = Tokens(other.def->DefaultValue);
            if (std::none_of(defaults.begin(), defaults.end(), [&](const std::string& token) { return Contains(otherDefaults, token); }))
                clashes.push_back(&other);
        }
        return clashes;
    }

    // An assignment waiting for the player's answer (render thread).
    struct Pending
    {
        const Binding* binding = nullptr;
        int slot = 0;
        std::string input;
        std::vector<const Binding*> clashes;
    };
    Pending g_pending;

    void Assign(ConfigDef<std::string>* def, int slot, const std::string& input)
    {
        std::vector<std::string> tokens = Tokens(def->Value);
        // The same input already in another slot of this binding moves to this one.
        std::erase_if(tokens, [&](const std::string& token) { return SameInput(token, input); });
        if (slot < int(tokens.size()))
            tokens.insert(tokens.begin() + slot, input);
        else
            tokens.push_back(input);
        if (tokens.size() > size_t(kSlots))
            tokens.resize(kSlots);
        SetBinding(def, std::move(tokens));
    }

    // Applies a finished capture, or drops a timed out one.
    void FinishCapture()
    {
        Capture capture;
        {
            std::lock_guard lock(g_captureMutex);
            if (g_capture.def == nullptr)
                return;
            if (g_capture.result.empty())
            {
                if (NowNs() - g_capture.startNs > kCaptureTimeoutNs)
                    g_capture = Capture{};
                return;
            }
            capture = std::move(g_capture);
            g_capture = Capture{};
        }
        if (capture.keyName)
        {
            *capture.def = capture.result;
            Changed(capture.def->Name.c_str(), capture.result);
            return;
        }
        if (const Binding* binding = FindBinding(capture.def))
            if (std::vector<const Binding*> clashes = Clashes(*binding, capture.result); !clashes.empty())
            {
                g_pending = Pending{ binding, capture.slot, capture.result, std::move(clashes) };
                return;
            }
        Assign(capture.def, capture.slot, capture.result);
    }

    // One slot of a binding: shows the input, A / click assigns, X / right click / Delete clears.
    void SlotButton(const Binding& binding, int slot, const std::vector<std::string>& tokens)
    {
        bool capturing;
        {
            std::lock_guard lock(g_captureMutex);
            capturing = g_capture.def == binding.def && g_capture.slot == slot;
        }
        const bool empty = slot >= int(tokens.size());
        const char* text = capturing ? "Press a key..." : empty ? "-" : TokenText(tokens[slot]);
        ImGui::PushID(slot);
        if (capturing)
            ImGui::PushStyleColor(ImGuiCol_Button, ImGuiMenu::Gold(0.55f));
        if (empty && !capturing)
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        if (ImGui::Button(text, ImVec2(-FLT_MIN, 0.0f)) && !capturing)
            StartCapture(binding.def, std::min(slot, int(tokens.size())), false);
        const bool clear = !empty && !capturing && (ImGui::IsItemClicked(ImGuiMouseButton_Right) ||
            (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false)) ||
            ((ImGui::IsItemFocused() || ImGui::IsItemHovered()) && ImGui::IsKeyPressed(ImGuiKey_Delete, false)));
        if (empty && !capturing)
            ImGui::PopStyleColor();
        if (capturing)
            ImGui::PopStyleColor();
        ImGui::PopID();
        if (clear)
        {
            std::vector<std::string> rest = tokens;
            rest.erase(rest.begin() + slot);
            SetBinding(binding.def, std::move(rest));
        }
    }

    void DrawKeymap()
    {
        ImGui::TextDisabled("A / click: assign   X / right click / Delete: clear   B: cancel assigning. Up to four keys or buttons per action.");
        if (ImGui::Button("Reset all to defaults"))
            ImGui::OpenPopup("Reset keys");
        if (ImGui::BeginPopupModal("Reset keys", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
        {
            ImGui::TextUnformatted("Reset every key and mouse binding to its default?");
            if (ImGui::Button("Reset", ImVec2(Em() * 6.0f, 0.0f)))
            {
                for (const Binding& binding : kBindings)
                    if (binding.def->Value != binding.def->DefaultValue)
                        SetBinding(binding.def, Tokens(binding.def->DefaultValue));
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(Em() * 6.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        if (g_pending.binding != nullptr && !ImGui::IsPopupOpen("Key in use"))
            ImGui::OpenPopup("Key in use");
        if (g_pending.binding != nullptr && ImGui::BeginPopupModal("Key in use", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
        {
            const Pending pending = g_pending;
            ImGui::Text("%s is already used by:", TokenText(pending.input));
            for (const Binding* clash : pending.clashes)
                ImGui::BulletText("%s", ActionText(*clash).c_str());
            ImGui::Text("Pressed together, the game may act on only one of them. Remove it there and use it for %s?", ActionText(*pending.binding).c_str());
            ImGui::Spacing();
            bool done = false;
            if (ImGui::Button("Remove it there", ImVec2(Em() * 9.0f, 0.0f)))
            {
                for (const Binding* clash : pending.clashes)
                {
                    std::vector<std::string> tokens = Tokens(clash->def->Value);
                    std::erase_if(tokens, [&](const std::string& token) { return SameInput(token, pending.input); });
                    SetBinding(clash->def, std::move(tokens));
                }
                Assign(pending.binding->def, pending.slot, pending.input);
                done = true;
            }
            ImGui::SameLine();
            if (ImGui::IsWindowAppearing())
                ImGui::SetKeyboardFocusHere();
            if (ImGui::Button("Cancel", ImVec2(Em() * 6.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                done = true;
            if (done)
            {
                g_pending = Pending{};
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        for (const Group& group : kGroups)
        {
            ImGuiMenu::Heading(group.name);
            const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoSavedSettings;
            if (!ImGui::BeginTable(group.name, 1 + kSlots, flags))
                continue;
            ImGui::TableSetupColumn("action", ImGuiTableColumnFlags_WidthStretch, 1.6f);
            for (int slot = 0; slot < kSlots; slot++)
                ImGui::TableSetupColumn(nullptr, ImGuiTableColumnFlags_WidthStretch, 1.0f);
            for (const Binding& binding : kBindings)
            {
                if (!group.contains(GroupIndex(binding)))
                    continue;
                ImGui::PushID(binding.name);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(DisplayName(binding.name, group.prefix).c_str());
                const std::vector<std::string> tokens = Tokens(binding.def->Value);
                for (int slot = 0; slot < kSlots; slot++)
                {
                    ImGui::TableNextColumn();
                    SlotButton(binding, slot, tokens);
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    }

    // Mouse & gyro

    void DrawMouse()
    {
        ImGuiMenu::Heading("Mouse");
        if (bool v = Config::MouseLook; Toggle("Mouse look", &v, "(the mouse turns the camera)"))
        {
            Config::MouseLook = v;
            Changed("mouse look", v ? "on" : "off");
        }
        if (float v = Config::MouseSensitivity; Stepper("Sensitivity", &v, 0.0f, 10.0f, 0.5f, "%.1f", "(each 2.5 doubles it)"))
        {
            Config::MouseSensitivity = v;
            Changed("mouse sensitivity", fmt::format("{}", v));
        }
        if (bool v = Config::InvertMouse; Toggle("Invert vertical", &v))
        {
            Config::InvertMouse = v;
            Changed("invert mouse", v ? "on" : "off");
        }

        ImGuiMenu::Heading("Gyro aim");
        ImGui::TextDisabled("Turns the aiming cameras with the controller's own gyro (DualSense, DualShock 4, Switch Pro, ...).");
        ImGui::TextDisabled("With Steam Input enabled for the game, Steam owns the gyro instead.");
        if (bool v = Config::GyroAim; Toggle("Gyro aim", &v))
        {
            Config::GyroAim = v;
            Changed("gyro aim", v ? "on" : "off");
        }
        ImGui::BeginDisabled(!Config::GyroAim);
        if (float v = Config::GyroSensitivity; Stepper("Sensitivity##gyro", &v, 0.0f, 10.0f, 0.5f, "%.1f", "(5: 1.5x the controller's rotation)"))
        {
            Config::GyroSensitivity = v;
            Changed("gyro sensitivity", fmt::format("{}", v));
        }
        {
            static constexpr const char* names[] = { "Player", "Yaw" };
            int index = Config::GyroSpace.Value == "Yaw" ? 1 : 0;
            if (Choice("Turn axis", &index, names, 2, index == 0 ? "(around the world's vertical, however it is held)" : "(the controller's own yaw axis)"))
            {
                Config::GyroSpace = std::string(names[index]);
                Changed("gyro space", names[index]);
            }
        }
        if (bool v = Config::GyroInvertY; Toggle("Invert vertical##gyro", &v))
        {
            Config::GyroInvertY = v;
            Changed("gyro invert", v ? "on" : "off");
        }
        if (float v = Config::GyroStickSpeed; Stepper("Stick speed", &v, 1.0f, 10.0f, 0.5f, "%.1fx", "(the stick's aiming turn while gyro aim is on)"))
        {
            Config::GyroStickSpeed = v;
            Changed("gyro stick speed", fmt::format("{}", v));
        }
        ImGui::EndDisabled();
    }

    // Extras

    void DrawExtras()
    {
        ImGuiMenu::Heading("Startup");
        if (bool v = Config::SkipIntro; Toggle("Skip intro", &v, "(faster startup: no legal screen and logos; from the next start)"))
        {
            Config::SkipIntro = v;
            Changed("skip intro", v ? "on" : "off");
        }

        ImGuiMenu::Heading("Cheats menu");
        if (bool v = Config::CheatsMenu; Toggle("Cheats menu", &v, "(teleport, god mode, time, weather, weapons, vehicles)"))
        {
            Config::CheatsMenu = v;
            Changed("cheats menu", v ? "on" : "off");
        }
        ImGui::BeginDisabled(!Config::CheatsMenu);
        RowLabel("Open / close key");
        bool capturing;
        {
            std::lock_guard lock(g_captureMutex);
            capturing = g_capture.def == &Config::CheatsMenuKey;
        }
        if (capturing)
            ImGui::PushStyleColor(ImGuiCol_Button, ImGuiMenu::Gold(0.55f));
        if (ImGui::Button(capturing ? "Press a key..." : Config::CheatsMenuKey.Value.c_str(), ImVec2(Em() * 8.0f, 0.0f)) && !capturing)
            StartCapture(&Config::CheatsMenuKey, 0, true);
        if (capturing)
            ImGui::PopStyleColor();
        Note("(also closes it; the pad: Back or B)");
        ImGui::EndDisabled();
    }
}

bool SettingsMenu::IsOpen()
{
    return g_open.load(std::memory_order_relaxed);
}

void SettingsMenu::SetOpen(bool open)
{
    if (g_open.exchange(open) == open)
        return;
    if (open)
        g_buildResolutions = true;
    else
    {
        CancelCapture();
        ImGuiMenu::NoteClosed();
    }
    LOGF_UTILITY("PC settings {}", open ? "opened" : "closed");
}

void SettingsMenu::ShowTab(std::string_view name)
{
    for (int tab = 0; tab < kTabCount; tab++)
    {
        const std::string_view tabName = kTabNames[tab];
        if (!name.empty() && name.size() <= tabName.size() && std::equal(name.begin(), name.end(), tabName.begin(),
            [](char a, char b) { return tolower(static_cast<unsigned char>(a)) == tolower(static_cast<unsigned char>(b)); }))
        {
            g_selectTab = tab;
            return;
        }
    }
}

void SettingsMenu::Press(const std::string& input)
{
    std::lock_guard lock(g_captureMutex);
    if (g_capture.def != nullptr && g_capture.result.empty())
        g_capture.result = input;
}

bool SettingsMenu::OnSDLEvent(const SDL_Event* event)
{
    if (!IsOpen())
        return false;
    {
        std::lock_guard lock(g_captureMutex);
        if (g_capture.def != nullptr)
        {
            if (!g_capture.result.empty())
                return event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_MOUSE_BUTTON_DOWN || event->type == SDL_EVENT_MOUSE_WHEEL;
            std::string& result = g_capture.result;
            switch (event->type)
            {
            case SDL_EVENT_KEY_DOWN:
                if (event->key.repeat)
                    return true;
                if (g_capture.keyName)
                    result = SDL_GetKeyName(event->key.key);
                else if (event->key.scancode == SDL_SCANCODE_COMMA)
                    result = "Comma"; // "," separates the inputs of a binding
                else if (event->key.scancode == SDL_SCANCODE_PERIOD)
                    result = "Period";
                else
                    result = SDL_GetScancodeName(event->key.scancode);
                return true;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            {
                constexpr int kButtons[] = { SDL_BUTTON_LEFT, SDL_BUTTON_RIGHT, SDL_BUTTON_MIDDLE, SDL_BUTTON_X1, SDL_BUTTON_X2 };
                for (int i = 0; i < 5; i++)
                    if (event->button.button == kButtons[i] && !g_capture.keyName)
                        result = fmt::format("Mouse{}", i + 1);
                return true;
            }
            case SDL_EVENT_MOUSE_WHEEL:
                if (!g_capture.keyName && event->wheel.y != 0.0f)
                    result = (event->wheel.y > 0.0f) != (event->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) ? "WheelUp" : "WheelDown";
                return true;
            case SDL_EVENT_KEY_UP:
            case SDL_EVENT_MOUSE_BUTTON_UP:
                return true;
            default:
                return false;
            }
        }
    }
    if (event->type == SDL_EVENT_KEY_DOWN && !event->key.repeat && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        switch (event->key.key)
        {
        case SDLK_ESCAPE: SetOpen(false); return true;
        case SDLK_Q: g_selectTab = (g_tab + kTabCount - 1) % kTabCount; return true;
        case SDLK_E: g_selectTab = (g_tab + 1) % kTabCount; return true;
        }
    }
    return false;
}

void SettingsMenu::Draw()
{
    if (!IsOpen() || !ImGuiMenu::PushStyle(true))
        return;
    if (g_buildResolutions.exchange(false))
        BuildResolutions();
    FinishCapture();
    const bool capturing = Capturing();
    if (capturing && ImGuiMenu::PadPressed(XAMINPUT_GAMEPAD_B))
        CancelCapture();
    else if (!capturing && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        if (ImGuiMenu::PadPressed(XAMINPUT_GAMEPAD_LEFT_SHOULDER))
            g_selectTab = (g_tab + kTabCount - 1) % kTabCount;
        if (ImGuiMenu::PadPressed(XAMINPUT_GAMEPAD_RIGHT_SHOULDER))
            g_selectTab = (g_tab + 1) % kTabCount;
    }
    bool close = !capturing && (ImGuiMenu::BackPressed() || ImGuiMenu::PadPressed(XAMINPUT_GAMEPAD_BACK));

    const ImGuiStyle& style = ImGui::GetStyle();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(float(Video::s_viewportWidth), float(Video::s_viewportHeight)), ImGuiCond_Always);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    bool open = true;
    ImGui::PushStyleColor(ImGuiCol_Text, ImGuiMenu::Gold()); // the title
    const bool visible = ImGui::Begin("PC settings", &open, flags);
    ImGui::PopStyleColor();
    if (visible)
    {
        if (ImGui::IsWindowAppearing())
        {
            ImGui::SetWindowFocus();
            g_pending = Pending{}; // left unanswered when the window last closed
        }
        const int select = g_selectTab.exchange(-1);
        if (ImGui::BeginTabBar("tabs"))
        {
            for (int tab = 0; tab < kTabCount; tab++)
            {
                const ImGuiTabItemFlags tabFlags = select == tab ? ImGuiTabItemFlags_SetSelected : 0;
                if (!ImGui::BeginTabItem(kTabNames[tab], nullptr, tabFlags))
                    continue;
                if (g_tab != tab)
                {
                    CancelCapture();
                    g_pending = Pending{};
                }
                g_tab = tab;
                const float footer = ImGui::GetFrameHeightWithSpacing() + style.ItemSpacing.y;
                if (ImGui::BeginChild("page", ImVec2(0.0f, -footer), ImGuiChildFlags_NavFlattened))
                {
                    switch (tab)
                    {
                    case kGraphics: DrawGraphics(); break;
                    case kKeymap:   DrawKeymap(); break;
                    case kMouse:    DrawMouse(); break;
                    case kExtras:   DrawExtras(); break;
                    }
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        ImGui::Separator();
        if (capturing)
            ImGui::TextDisabled("Press the key or mouse button to assign   B: cancel");
        else
            ImGui::TextDisabled("LB/RB, Q/E: tabs   A: select   B / Back / Esc: back to the game menu   Changes apply at once and are saved");
    }
    ImGui::End();
    ImGuiMenu::PopStyle();
    if (!open || close)
        SetOpen(false);
}

void SettingsMenu::ApplyOnMainThread()
{
    if (g_windowPending.exchange(false))
        GameWindow::SetFullscreen(Config::Fullscreen);
    if (g_savePending.exchange(false))
        Config::Save();
}
