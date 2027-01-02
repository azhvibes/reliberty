// PC settings, see settings_menu.h. On the left the settings of a tab, on the right what the selected
// one does: its options, a picture where that helps, and which games it applies to.

#include "settings_menu.h"
#include "menu_kit.h"
#include "settings_pictures.h"
#include <os/logger.h>
#include <SDL3/SDL.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <mutex>
#include <vector>

namespace
{
    using MenuKit::Canvas;
    using MenuKit::Color;
    using MenuKit::Key;
    using MenuKit::Rect;

    SettingsMenu::Host* g_host = nullptr;
    std::atomic<bool> g_open{ false };
    std::atomic<bool> g_opened{ false }; // Draw: the menu opened since the last frame
    std::atomic<int> g_selectTab{ -1 };

    int64_t NowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // What the menu offers

    struct Option { std::string name, note; };

    struct Binding { int index; const char* name; ConfigDef<std::string>* def; };

    struct Setting
    {
        std::string label, text;
        std::vector<IConfigDef*> defs; // what "only this game" covers

        // One of several options...
        std::vector<Option> options;
        std::function<int(bool byDefault)> get;
        std::function<void(int)> set;
        SettingsPictures::Picture picture = SettingsPictures::Picture::None;

        // ... or a number ...
        ConfigDef<float>* number = nullptr;
        float min = 0.0f, max = 0.0f, step = 0.0f;
        const char* format = "%.1f";

        // ... or keys ...
        ConfigDef<std::string>* keys = nullptr;
        int slots = 0;
        const Binding* binding = nullptr; // a game action, null for the cheats menu's key (an SDL key name)

        // ... or something to do.
        std::function<void()> action;

        const char* id = "";
        const char* need = "";     // id of the switch that has to be on
        const char* when = "";     // takes effect ...
        const char* fixed = "";    // why it can't differ between games

        bool PerGame() const { return !defs.empty() && *fixed == 0 && keys == nullptr; }
    };

    struct Item
    {
        std::string heading; // or
        Setting setting;
    };

    struct Tab
    {
        const char* name;
        std::vector<Item> items;
        int selected = 0;
        std::vector<Setting*> Settings()
        {
            std::vector<Setting*> settings;
            for (Item& item : items)
                if (item.heading.empty())
                    settings.push_back(&item.setting);
            return settings;
        }
    };

    std::vector<Tab> g_tabs; // the thread that draws
    int g_tab = 0;
    int g_slot = -1;         // the key slot selected in the details, -1: the list has the selection
    bool g_confirm = false;  // an action was chosen once; again does it
    std::string g_status;
    float g_scroll = 0.0f;
    int64_t g_frameNs = 0;

    void Changed(const Setting& setting, const std::string& value)
    {
        LOGF_UTILITY("PC settings: {} -> {}", setting.label, value);
        for (const IConfigDef* def : setting.defs)
            g_host->Changed(def);
        g_host->Save();
    }

    // One option per value.
    template<typename T>
    Setting Choice(const char* label, const char* text, ConfigDef<T>& def, std::vector<std::pair<T, Option>> values)
    {
        Setting setting;
        setting.label = label;
        setting.text = text;
        setting.defs = { &def };
        std::vector<T> list;
        for (auto& [value, option] : values)
        {
            list.push_back(value);
            setting.options.push_back(std::move(option));
        }
        setting.get = [&def, list](bool byDefault)
        {
            const T& value = byDefault ? def.DefaultValue : def.Value;
            size_t best = 0;
            for (size_t i = 0; i < list.size(); i++)
            {
                if constexpr (std::is_arithmetic_v<T> && !std::is_same_v<T, bool>)
                    best = std::fabs(double(list[i]) - double(value)) < std::fabs(double(list[best]) - double(value)) ? i : best;
                else if (list[i] == value)
                    best = i;
            }
            return int(best);
        };
        setting.set = [&def, list](int index) { def = list[size_t(index)]; };
        return setting;
    }

    Setting Toggle(const char* label, const char* text, ConfigDef<bool>& def, const char* off = "", const char* on = "")
    {
        return Choice<bool>(label, text, def, { { false, { "Off", off } }, { true, { "On", on } } });
    }

    Setting Number(const char* label, const char* text, ConfigDef<float>& def, float min, float max, float step, const char* format)
    {
        Setting setting;
        setting.label = label;
        setting.text = text;
        setting.defs = { &def };
        setting.number = &def;
        setting.min = min;
        setting.max = max;
        setting.step = step;
        setting.format = format;
        return setting;
    }

    Item Heading(const char* text)
    {
        Item item;
        item.heading = text;
        return item;
    }

    Item Of(Setting setting, const char* id = "", const char* need = "")
    {
        setting.id = id;
        setting.need = need;
        return { {}, std::move(setting) };
    }

    // The resolutions that fit the screen, 720p always, and the one that is set (the screen may have
    // been larger then).
    std::vector<std::pair<float, Option>> Resolutions()
    {
        struct Resolution { int width, height; float scale; Option option; };
        static const Resolution kResolutions[] =
        {
            { 1280, 720,  1.0f, { "1280x720", "What the console rendered" } },
            { 1920, 1080, 1.5f, { "1920x1080", "" } },
            { 2560, 1440, 2.0f, { "2560x1440", "" } },
            { 3840, 2160, 3.0f, { "3840x2160", "Needs a strong graphics card" } },
        };
        int width = 0, height = 0;
        const bool known = g_host->ScreenSize(width, height);
        std::vector<std::pair<float, Option>> offered;
        for (const Resolution& resolution : kResolutions)
        {
            if (!known || (resolution.width <= width && resolution.height <= height) || resolution.scale == 1.0f ||
                std::fabs(resolution.scale - Config::ResolutionScale) < 0.001f)
                offered.push_back({ resolution.scale, resolution.option });
        }
        return offered;
    }

    // Key bindings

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
        bool active = false;
        bool keyName = false; // an SDL key name (CheatsMenuKey) instead of a scancode name, keys only
        int64_t startNs = 0;
        std::string result;   // the input, once pressed
    };
    std::mutex g_captureMutex;
    Capture g_capture;
    constexpr int64_t kCaptureTimeoutNs = 8'000'000'000;

    bool Capturing()
    {
        std::lock_guard lock(g_captureMutex);
        return g_capture.active;
    }

    void CancelCapture()
    {
        std::lock_guard lock(g_captureMutex);
        g_capture = Capture{};
    }

    void SetBinding(ConfigDef<std::string>* def, const std::vector<std::string>& tokens)
    {
        const std::string value = Join(tokens);
        g_host->SetBinding(def, value);
        LOGF_UTILITY("PC settings: {} -> {}", def->Name, value);
        g_host->Save();
        g_status = "Saved";
    }

    // When an assigned input is also bound to actions that can be active at the same time, the
    // game only acts on one of them: the menu asks first (DrawPending).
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

    // An assignment waiting for the player's answer.
    struct Pending
    {
        const Binding* binding = nullptr;
        int slot = 0;
        std::string input;
        std::vector<const Binding*> clashes;
        int answer = 0; // 0: use it here, 1: cancel
    };
    Pending g_pending;

    void Assign(ConfigDef<std::string>* def, int slot, const std::string& input)
    {
        std::vector<std::string> tokens = Tokens(def->Value);
        // The same input already in another slot of this binding moves to this one.
        if (slot < int(tokens.size()))
            tokens[size_t(slot)] = input;
        else
            tokens.push_back(input);
        const size_t at = std::min(size_t(slot), tokens.size() - 1);
        std::vector<std::string> result;
        for (size_t i = 0; i < tokens.size(); i++)
            if (i == at || !SameInput(tokens[i], input))
                result.push_back(tokens[i]);
        SetBinding(def, result);
    }

    void ResetAllKeys()
    {
        for (const Binding& binding : kBindings)
            if (binding.def->Value != binding.def->DefaultValue)
                SetBinding(binding.def, Tokens(binding.def->DefaultValue));
        g_status = "All keys are at their defaults";
    }

    void Build()
    {
        using SettingsPictures::Picture;
        g_tabs.clear();

        Tab graphics{ "Graphics", {} };
        auto& g = graphics.items;
        g.push_back(Heading("Display"));
        g.push_back(Of(Choice<bool>("Display mode", "How the game appears on your desktop.", Config::Fullscreen,
            { { true, { "Fullscreen", "Covers the whole screen" } }, { false, { "Windowed", "A window sized to the render resolution" } } })));
        g.push_back(Of(Choice<float>("Render resolution", "How many pixels the game draws. Higher is sharper and costs performance. "
            "Only resolutions that fit your screen are listed.", Config::ResolutionScale, Resolutions())));
        g.back().setting.picture = Picture::Resolution;
        g.push_back(Of(Choice<EAspectRatio>("Aspect ratio", "What to do on a screen that is not 16:9.", Config::AspectRatio,
            { { EAspectRatio::Fit, { "Keep 16:9", "Black bars on other screens" } }, { EAspectRatio::Stretch, { "Stretch", "Fills the screen, distorts the image" } } })));
        g.back().setting.picture = Picture::Aspect;
        g.push_back(Of(Choice<bool>("Image scaling", "Used when the image is resized to fit the window or screen.", Config::SmoothScaling,
            { { false, { "Sharp", "Hard pixel edges" } }, { true, { "Smooth", "Blends between pixels" } } })));
        g.back().setting.picture = Picture::Scaling;
        g.push_back(Of(Toggle("VSync", "Shows each frame only when the screen is ready for it.", Config::VSync, "Lowest delay, the image can tear", "No tearing")));
        // The game runs at most at the vblank rate (60 Hz), so there is nothing above 60 to offer.
        g.push_back(Of(Choice<int32_t>("Frame limit", "The highest number of frames per second.", Config::FPS,
            { { 30, { "30", "Like the console" } }, { 60, { "60", "The most the game supports" } } })));
        g.push_back(Of(Toggle("Show FPS", "Shows the frame rate in a corner of the screen while you play.", Config::ShowFPS)));

        g.push_back(Heading("Quality"));
        {
            // GTA IV's own edge blend, temporal, or temporal on top of the edge blend (issue #47).
            Setting aa;
            aa.label = "Anti-aliasing";
            aa.text = "Smooths jagged edges and shimmering details.";
            aa.defs = { &Config::EdgeAntiAliasing, &Config::TemporalAA };
            aa.options = { { "Off", "Raw edges" }, { "Edges", "The game\u2019s own edge smoothing" }, { "TAA", "Blends frames, calms shimmer" },
                { "TAA + edges", "Both, the softest image" } };
            aa.get = [](bool byDefault)
            {
                const auto value = [&](const ConfigDef<bool>& def) { return byDefault ? def.DefaultValue : def.Value; };
                return (value(Config::TemporalAA) ? 2 : 0) + (value(Config::EdgeAntiAliasing) ? 1 : 0);
            };
            aa.set = [](int index)
            {
                Config::EdgeAntiAliasing = (index & 1) != 0;
                Config::TemporalAA = (index & 2) != 0;
            };
            aa.picture = Picture::AntiAliasing;
            g.push_back(Of(std::move(aa)));
        }
        g.push_back(Of(Choice<uint32_t>("Anisotropic filtering", "Keeps roads and floors sharp when seen at a flat angle.", Config::AnisotropicFiltering,
            { { 0, { "Off", "What the game asks for" } }, { 2, { "2x", "" } }, { 4, { "4x", "" } }, { 8, { "8x", "" } }, { 16, { "16x", "Sharpest" } } })));
        g.back().setting.picture = Picture::Anisotropic;
        g.push_back(Of(Toggle("Shadow filtering", "Softens the edges of shadows cast by the sun.", Config::ShadowFiltering, "Stepped shadow edges", "Soft shadow edges")));
        g.back().setting.picture = Picture::Shadow;
        g_tabs.push_back(std::move(graphics));

        Tab keyboard{ "Keyboard", {} };
        for (const Group& group : kGroups)
        {
            keyboard.items.push_back(Heading(group.name));
            for (const Binding& binding : kBindings)
            {
                if (!group.contains(GroupIndex(binding)))
                    continue;
                Setting setting;
                setting.label = DisplayName(binding.name, group.prefix);
                setting.text = "Up to four keys or mouse buttons for this action. Any of them works.";
                setting.keys = binding.def;
                setting.slots = kSlots;
                setting.binding = &binding;
                keyboard.items.push_back(Of(std::move(setting)));
            }
        }
        {
            Setting reset;
            reset.label = "Reset all keys";
            reset.text = "Sets every key and mouse button in this list back to its default.";
            reset.action = ResetAllKeys;
            keyboard.items.push_back(Heading("All keys"));
            keyboard.items.push_back(Of(std::move(reset)));
        }
        g_tabs.push_back(std::move(keyboard));

        Tab mouse{ "Mouse & gyro", {} };
        auto& m = mouse.items;
        m.push_back(Heading("Mouse"));
        m.push_back(Of(Toggle("Mouse look", "Turns the camera directly with the mouse, without the stick\u2019s acceleration.", Config::MouseLook,
            "The mouse does not move the camera", "The mouse turns the camera"), "look"));
        m.push_back(Of(Number("Sensitivity", "How far the camera turns for the same mouse movement. Each 2.5 steps doubles it.",
            Config::MouseSensitivity, 0.0f, 10.0f, 0.5f, "%.1f"), "", "look"));
        m.push_back(Of(Toggle("Invert vertical", "Swaps up and down for the mouse.", Config::InvertMouse, "Mouse up looks up", "Mouse up looks down"), "", "look"));
        m.push_back(Heading("Gyro aim"));
        m.push_back(Of(Toggle("Gyro aim", "Aims by turning the controller. Works while aiming, with a DualSense, DualShock 4, Switch Pro and others. "
            "With Steam Input on, Steam uses the gyro instead.", Config::GyroAim), "gyro"));
        m.push_back(Of(Number("Sensitivity", "How far the aim turns with the controller. 5 is one and a half times the controller\u2019s own turn.",
            Config::GyroSensitivity, 0.0f, 10.0f, 0.5f, "%.1f"), "", "gyro"));
        m.push_back(Of(Choice<std::string>("Turn axis", "Which turn of the controller moves the aim sideways.", Config::GyroSpace,
            { { "Player", { "Player", "Left and right stay level, however you hold it" } }, { "Yaw", { "Yaw", "Follows the controller\u2019s own axis" } } }), "", "gyro"));
        m.push_back(Of(Toggle("Invert vertical", "Swaps up and down for the gyro.", Config::GyroInvertY), "", "gyro"));
        m.push_back(Of(Number("Stick speed", "How much faster the stick turns the aim while gyro aim is on. The gyro does the fine aim, the stick the big turns.",
            Config::GyroStickSpeed, 1.0f, 10.0f, 0.5f, "%.1fx"), "", "gyro"));
        g_tabs.push_back(std::move(mouse));

        Tab general{ "General", {} };
        auto& e = general.items;
        e.push_back(Heading("Startup"));
        e.push_back(Of(Choice<EShowLauncher>("Show launcher", "When reliberty opens the launcher first.", Config::ShowLauncher,
            { { EShowLauncher::SeveralGames, { "With several games", "One installed game starts directly" } }, { EShowLauncher::Always, { "Always", "Also with one game installed" } } })));
        e.back().setting.fixed = "Belongs to the launcher, not to a game";
        e.push_back(Of(Toggle("Skip intro", "Makes the game start faster.", Config::SkipIntro, "Plays the legal screen and logos", "Goes straight to the game")));
        if (g_host->InGame())
            e.back().setting.when = "the next time the game starts";
        e.push_back(Heading("Controls"));
        e.push_back(Of(Choice<EButtonPrompts>("Button prompts", "The buttons shown in the game\u2019s texts. Moving the mouse never changes them.", Config::ButtonPrompts,
            { { EButtonPrompts::Auto, { "Automatic", "Follows the last key or controller button" } },
              { EButtonPrompts::Xbox, { "Xbox", "" } }, { EButtonPrompts::PlayStation, { "PlayStation", "" } }, { EButtonPrompts::Keyboard, { "Keyboard", "The keys set in the Keyboard tab" } } })));
        e.push_back(Heading("Menus"));
        e.push_back(Of(Choice<float>("Menu size", "The size of these menus. Larger helps on small handheld screens.", Config::MenuScale,
            { { 0.8f, { "80%", "" } }, { 0.9f, { "90%", "" } }, { 1.0f, { "100%", "" } }, { 1.1f, { "110%", "" } }, { 1.25f, { "125%", "" } }, { 1.5f, { "150%", "" } }, { 1.75f, { "175%", "" } } })));
        e.push_back(Heading("Cheats"));
        e.push_back(Of(Toggle("Cheats menu", "Teleport, god mode, time, weather, weapons and vehicles, in a menu of its own.", Config::CheatsMenu), "cheats"));
        {
            Setting key;
            key.label = "Cheats menu key";
            key.text = "Opens and closes the cheats menu.";
            key.keys = &Config::CheatsMenuKey;
            key.slots = 1;
            e.push_back(Of(std::move(key), "", "cheats"));
        }
        e.push_back(Heading("Logs"));
        e.push_back(Of(Choice<int32_t>("Keep logs", "How many runs\u2019 logs and crash reports are kept. When there are that many, the oldest is removed as the game starts. "
            "They stay on this device; attach one when you report a problem.", Config::KeepLogs,
            { { 0, { "Off", "No logs and no crash reports" } }, { 5, { "5 runs", "" } }, { 10, { "10 runs", "" } }, { 20, { "20 runs", "" } }, { 50, { "50 runs", "" } },
              { -1, { "All", "None is ever removed" } } })));
        e.back().setting.fixed = "The same for all games";
        if (g_host->InGame())
            e.back().setting.when = "the next time the game starts";
        g_tabs.push_back(std::move(general));
    }

    // The selected setting and what can be done with it

    Setting& Current()
    {
        Tab& tab = g_tabs[size_t(g_tab)];
        const std::vector<Setting*> settings = tab.Settings();
        tab.selected = std::clamp(tab.selected, 0, int(settings.size()) - 1);
        return *settings[size_t(tab.selected)];
    }

    // The switch that has to be on first, or null.
    const Setting* Missing(const Setting& setting)
    {
        if (*setting.need == 0)
            return nullptr;
        for (Tab& tab : g_tabs)
            for (const Setting* other : tab.Settings())
                if (strcmp(other->id, setting.need) == 0)
                    return other->get(false) == 0 ? other : nullptr;
        return nullptr;
    }

    std::string Lower(std::string text)
    {
        if (!text.empty())
            text[0] = char(tolower(static_cast<unsigned char>(text[0])));
        return text;
    }

    bool Usable(const Setting& setting)
    {
        const Setting* missing = Missing(setting);
        if (missing != nullptr)
            g_status = "Turn on " + Lower(missing->label) + " first";
        return missing == nullptr;
    }

    bool OnlyThisGame(const Setting& setting)
    {
        return setting.PerGame() && std::any_of(setting.defs.begin(), setting.defs.end(), [](const IConfigDef* def) { return def->IsGameOnly(); });
    }

    std::string NumberText(const Setting& setting, float value)
    {
        char text[32];
        snprintf(text, sizeof(text), setting.format, value);
        return text;
    }

    std::string ValueText(const Setting& setting)
    {
        return setting.number != nullptr ? NumberText(setting, setting.number->Value) : setting.options[size_t(setting.get(false))].name;
    }

    void SetOption(Setting& setting, int index)
    {
        if (index == setting.get(false))
            return;
        setting.set(index);
        Changed(setting, ValueText(setting));
        g_status = "Saved";
    }

    void SetNumber(Setting& setting, float value)
    {
        value = std::clamp(std::round(value / setting.step) * setting.step, setting.min, setting.max);
        if (value == setting.number->Value)
            return;
        *setting.number = value;
        Changed(setting, ValueText(setting));
        g_status = "Saved";
    }

    void Change(int direction, bool wrap)
    {
        Setting& setting = Current();
        if ((setting.options.empty() && setting.number == nullptr) || !Usable(setting))
            return;
        if (setting.number != nullptr)
        {
            if (!wrap)
                SetNumber(setting, setting.number->Value + float(direction) * setting.step);
            return;
        }
        const int count = int(setting.options.size());
        const int index = setting.get(false) + direction;
        SetOption(setting, wrap || count == 2 ? (index + count) % count : std::clamp(index, 0, count - 1));
    }

    void SelectTab(int tab)
    {
        g_tab = (tab + int(g_tabs.size())) % int(g_tabs.size());
        g_slot = -1;
        g_status.clear();
        g_confirm = false;
        g_scroll = -1.0f; // no scrolling animation
    }

    void SelectSetting(int index)
    {
        g_tabs[size_t(g_tab)].selected = index;
        g_slot = -1;
        g_status.clear();
        g_confirm = false;
    }

    std::vector<std::string> KeysOf(const Setting& setting)
    {
        if (setting.binding != nullptr)
            return Tokens(setting.keys->Value);
        return { setting.keys->Value };
    }

    void StartCapture(const Setting& setting)
    {
        g_status.clear();
        std::lock_guard lock(g_captureMutex);
        g_capture = Capture{ true, setting.binding == nullptr, NowNs(), {} };
    }

    void Accept()
    {
        Setting& setting = Current();
        g_status.clear();
        if (setting.keys != nullptr)
        {
            if (!Usable(setting))
                return;
            if (g_slot < 0)
                g_slot = 0;
            else
                StartCapture(setting);
        }
        else if (setting.action)
        {
            if (!g_confirm)
                g_status = "Press again to confirm";
            else
                setting.action();
            g_confirm = !g_confirm;
        }
        else
            Change(1, true);
    }

    void ClearSlot(Setting& setting, int slot)
    {
        std::vector<std::string> tokens = KeysOf(setting);
        if (setting.binding == nullptr || slot < 0 || slot >= int(tokens.size()))
            return;
        tokens.erase(tokens.begin() + slot);
        SetBinding(setting.keys, tokens);
    }

    void ToDefault()
    {
        Setting& setting = Current();
        if (setting.keys != nullptr)
        {
            if (g_slot >= 0 && setting.binding != nullptr)
                ClearSlot(setting, g_slot);
            else if (setting.keys->Value != setting.keys->DefaultValue)
                SetBinding(setting.keys, Tokens(setting.keys->DefaultValue));
            return;
        }
        if (setting.number != nullptr)
            SetNumber(setting, setting.number->DefaultValue);
        else if (!setting.options.empty())
            SetOption(setting, setting.get(true));
        else
            return;
        g_status = "Set to the default";
    }

    void ToggleScope()
    {
        Setting& setting = Current();
        if (!setting.PerGame() || g_host->Game().key.empty())
            return;
        const bool gameOnly = !OnlyThisGame(setting);
        for (IConfigDef* def : setting.defs)
            def->SetGameOnly(gameOnly);
        Changed(setting, ValueText(setting) + (gameOnly ? " (only this game)" : " (all games)"));
        g_status = gameOnly ? "Now only for " + g_host->GameTitle() : "Same in all games again";
    }

    void AnswerPending(bool use)
    {
        const Pending pending = std::exchange(g_pending, Pending{});
        if (!use)
            return;
        for (const Binding* clash : pending.clashes)
        {
            std::vector<std::string> tokens = Tokens(clash->def->Value);
            std::erase_if(tokens, [&](const std::string& token) { return SameInput(token, pending.input); });
            SetBinding(clash->def, tokens);
        }
        Assign(pending.binding->def, pending.slot, pending.input);
    }

    // Applies a finished capture, or drops a timed out one.
    void FinishCapture()
    {
        std::string input;
        {
            std::lock_guard lock(g_captureMutex);
            if (!g_capture.active)
                return;
            if (g_capture.result.empty())
            {
                if (NowNs() - g_capture.startNs > kCaptureTimeoutNs)
                    g_capture = Capture{};
                return;
            }
            input = std::exchange(g_capture, Capture{}).result;
        }
        MenuKit::TakeKeys(); // nothing pressed meanwhile is for the menu
        Setting& setting = Current();
        if (setting.keys == nullptr || g_slot < 0)
            return;
        if (setting.binding == nullptr)
        {
            *setting.keys = input;
            LOGF_UTILITY("PC settings: {} -> {}", setting.keys->Name, input);
            g_host->Save();
            g_status = "Saved";
            return;
        }
        if (std::vector<const Binding*> clashes = Clashes(*setting.binding, input); !clashes.empty())
        {
            g_pending = Pending{ setting.binding, g_slot, input, std::move(clashes) };
            return;
        }
        Assign(setting.keys, g_slot, input);
    }

    void OnKey(Key key)
    {
        if (Capturing())
        {
            if (key == Key::Back)
                CancelCapture();
            return;
        }
        if (g_pending.binding != nullptr)
        {
            if (key == Key::Up || key == Key::Down)
                g_pending.answer = 1 - g_pending.answer;
            else if (key == Key::Accept)
                AnswerPending(g_pending.answer == 0);
            else if (key == Key::Back)
                AnswerPending(false);
            return;
        }
        Setting& setting = Current();
        switch (key)
        {
        case Key::Up:
        case Key::Down:
        {
            const int direction = key == Key::Up ? -1 : 1;
            if (g_slot >= 0)
            {
                g_status.clear();
                g_slot = std::clamp(g_slot + direction, 0, std::min(setting.slots - 1, int(KeysOf(setting).size())));
                break;
            }
            const int count = int(g_tabs[size_t(g_tab)].Settings().size());
            SelectSetting((g_tabs[size_t(g_tab)].selected + direction + count) % count);
            break;
        }
        case Key::Left:
            if (g_slot >= 0)
                g_slot = -1;
            else
                Change(-1, false);
            break;
        case Key::Right:
            if (setting.keys == nullptr)
                Change(1, false);
            else if (g_slot < 0)
                Accept();
            break;
        case Key::Accept: Accept(); break;
        case Key::Default: ToDefault(); break;
        case Key::Scope: ToggleScope(); break;
        case Key::PrevTab: SelectTab(g_tab - 1); break;
        case Key::NextTab: SelectTab(g_tab + 1); break;
        case Key::Back:
            if (g_slot >= 0)
                g_slot = -1;
            else
                SettingsMenu::SetOpen(false);
            break;
        }
    }

    // Drawing

    constexpr ImU32 kText = Color(0xA4A4A4), kTextOff = Color(0x5C5C5C), kWhite = Color(0xFFFFFF), kDim = Color(0x8A8A8A);

    // Where things go; in the design's units at its own size, less room when the menus are enlarged.
    struct Layout
    {
        bool compact;       // no line above the tabs
        float margin;
        float tabs;         // the tabs' middle
        float top, bottom;  // the rules
        float footer;       // the hints' middle
        Rect list, details;
        bool indicators;    // dots and bars beside the values
    };

    Layout LayOut(const Canvas& c)
    {
        Layout l;
        l.compact = c.height < 900.0f;
        l.margin = c.width < 1500.0f ? 56.0f : 96.0f;
        l.tabs = l.compact ? 60.0f : 130.0f;
        l.top = l.compact ? 104.0f : 178.0f;
        l.bottom = c.height - (l.compact ? 76.0f : 98.0f) - 3.0f;
        l.footer = c.height - (l.compact ? 38.0f : 60.0f);
        const float listWidth = std::max(560.0f, c.width * 0.479f);
        l.list = { l.margin - 24.0f, l.top + 18.0f, listWidth, l.bottom - l.top - 33.0f };
        const float x = l.list.Right() + (c.width < 1500.0f ? 48.0f : 80.0f);
        l.details = { x, l.top + 36.0f, c.width - l.margin - x, l.bottom - l.top - 60.0f };
        l.indicators = listWidth > 700.0f;
        return l;
    }

    void DrawTabs(const Canvas& c, const Layout& l, ImU32 accent)
    {
        const float gap = l.compact ? 36.0f : 48.0f;
        float size = 52.0f, names = 0.0f;
        for (const Tab& tab : g_tabs)
            names += c.TextWidth(tab.name, size);
        const float room = c.width - l.margin * 2.0f - gap * float(g_tabs.size() + 1)
            - c.Button(0.0f, 0.0f, "LB", "Q", false) - c.Button(0.0f, 0.0f, "RB", "E", false);
        size *= std::min(1.0f, room / names);

        const float middle = l.tabs;
        float x = l.margin;
        const auto button = [&](const char* pad, const char* keyboard, int direction)
        {
            const float width = c.Button(x, middle, pad, keyboard);
            if (c.Clicked({ x, middle - 24.0f, width, 48.0f }))
                MenuKit::Push(direction < 0 ? Key::PrevTab : Key::NextTab);
            x += width + gap;
        };
        button("LB", "Q", -1);
        int clicked = -1;
        for (size_t i = 0; i < g_tabs.size(); i++)
        {
            const float width = c.TextWidth(g_tabs[i].name, size);
            const Rect rect{ x, middle - 32.0f, width, 64.0f };
            c.Text(x, middle, g_tabs[i].name, size, int(i) == g_tab ? accent : c.Hovered(rect) ? Color(0xC8C8C8) : kDim);
            if (c.Clicked(rect))
                clicked = int(i);
            x += width + gap;
        }
        button("RB", "E", 1);
        if (clicked >= 0 && clicked != g_tab && !Capturing())
        {
            g_pending = Pending{};
            SelectTab(clicked);
        }
    }

    void DrawValue(const Canvas& c, const Layout& l, Setting& setting, const Rect& row, bool selected, bool off, ImU32 text, ImU32 accent)
    {
        const float middle = row.Middle();
        float right = row.Right() - 24.0f;
        const ImU32 mark = off ? Color(0x777777) : accent, blank = Color(0x4B4B4B);
        const int count = int(setting.options.size()), index = count != 0 ? setting.get(false) : 0;
        if (l.indicators)
        {
            constexpr float kDot = 13.0f, kGap = 9.0f;
            if (count != 0)
            {
                float x = right - kDot * 0.5f;
                for (int i = count - 1; i >= 0; i--, x -= kDot + kGap)
                    c.Dot(x, middle, kDot, i == index ? mark : blank);
            }
            else
            {
                const Rect bar{ right - 140.0f, middle - 3.0f, 140.0f, 6.0f };
                c.Fill(bar, blank);
                c.Fill({ bar.x, bar.y, bar.w * std::clamp((setting.number->Value - setting.min) / (setting.max - setting.min), 0.0f, 1.0f), bar.h }, mark);
            }
            right -= 158.0f;
        }
        const std::string value = ValueText(setting);
        const float width = c.TextWidth(value, 25.0f);
        const float x = right - 28.0f - width;
        c.Text(x, middle, value, 25.0f, text);
        if (!selected)
            return;
        const bool first = count == 2 ? false : count != 0 ? index == 0 : setting.number->Value <= setting.min;
        const bool last = count == 2 ? false : count != 0 ? index == count - 1 : setting.number->Value >= setting.max;
        c.Arrow(x - 22.0f, middle, -1.0f, 0.0f, 12.0f, Color(0xFFFFFF, first ? 0.25f : 1.0f));
        c.Arrow(right - 6.0f, middle, 1.0f, 0.0f, 12.0f, Color(0xFFFFFF, last ? 0.25f : 1.0f));
        if (c.Clicked({ x - 40.0f, row.y, 34.0f, row.h }))
            MenuKit::Push(Key::Left);
        else if (c.Clicked({ right - 24.0f, row.y, 34.0f, row.h }))
            MenuKit::Push(Key::Right);
        else if (c.Clicked(row))
            MenuKit::Push(Key::Accept);
    }

    void DrawKeys(const Canvas& c, const Setting& setting, const Rect& row, float labelRight)
    {
        constexpr float kSize = 24.0f, kGap = 10.0f;
        std::vector<std::string> names;
        for (const std::string& token : KeysOf(setting))
            names.push_back(TokenText(token));
        const auto width = [&](const std::string& name) { return c.TextWidth(name, kSize) + 30.0f; };
        // As many as fit; the rest as a number.
        size_t shown = std::min<size_t>(names.size(), 3);
        const auto total = [&]
        {
            float sum = shown < names.size() ? width("+1") + kGap : 0.0f;
            for (size_t i = 0; i < shown; i++)
                sum += width(names[i]) + (i > 0 ? kGap : 0.0f);
            return sum;
        };
        while (shown > 1 && total() > row.Right() - 24.0f - labelRight - 20.0f)
            shown--;
        if (shown < names.size())
        {
            names[shown] = "+" + std::to_string(names.size() - shown);
            names.resize(shown + 1);
        }
        float x = row.Right() - 24.0f;
        for (size_t i = names.size(); i-- > 0;)
        {
            const float w = width(names[i]);
            x -= w;
            c.Frame({ x, row.Middle() - 20.0f, w, 40.0f }, Color(0x5A5A5A), 2.0f, 6.0f);
            c.Text(x + 15.0f, row.Middle(), names[i], kSize, Color(0xCFCFCF));
            x -= kGap;
        }
    }

    void DrawList(const Canvas& c, const Layout& l, ImU32 accent, float seconds)
    {
        constexpr float kRow = 62.0f, kHeading = 62.0f, kFirstHeading = 52.0f;
        Tab& tab = g_tabs[size_t(g_tab)];

        float height = 0.0f, selectedTop = 0.0f;
        {
            int index = 0;
            for (size_t i = 0; i < tab.items.size(); i++)
            {
                if (!tab.items[i].heading.empty())
                {
                    height += i == 0 ? kFirstHeading : kHeading;
                    continue;
                }
                if (index++ == tab.selected)
                    selectedTop = height;
                height += kRow;
            }
        }
        const float hidden = std::max(0.0f, height - l.list.h);
        const float target = tab.selected == 0 ? 0.0f : std::clamp(selectedTop - l.list.h * 0.5f + kRow * 0.5f, 0.0f, hidden);
        g_scroll = g_scroll < 0.0f ? target : target + (g_scroll - target) * std::exp(-seconds * 22.0f);
        if (std::fabs(g_scroll - target) < 0.5f)
            g_scroll = target;

        if (hidden > 0.0f)
        {
            const Rect track{ l.list.Right() + 8.0f, l.list.y + 14.0f, 4.0f, l.list.h - 28.0f };
            c.Fill(track, Color(0x1C1C1C));
            c.Fill({ track.x, track.y + g_scroll / height * track.h, track.w, l.list.h / height * track.h }, Color(0x6A6A6A));
        }

        c.Clip(l.list);
        const bool mouseInside = c.Hovered(l.list) && !Capturing() && g_pending.binding == nullptr;
        int index = 0, clicked = -1;
        float y = l.list.y - g_scroll;
        for (size_t i = 0; i < tab.items.size(); i++)
        {
            Item& item = tab.items[i];
            if (!item.heading.empty())
            {
                const float h = i == 0 ? kFirstHeading : kHeading;
                c.Text(l.list.x + 24.0f, y + h - 24.0f, item.heading, 24.0f, Color(0x777777));
                y += h;
                continue;
            }
            const Rect row{ l.list.x, y, l.list.w, kRow };
            y += kRow;
            const int me = index++;
            if (row.Bottom() < l.list.y || row.y > l.list.Bottom())
                continue;
            Setting& setting = item.setting;
            const bool selected = me == tab.selected, off = Missing(setting) != nullptr;
            if (selected)
                c.Selection(row, accent);
            const ImU32 text = selected ? (off ? kDim : kWhite) : off ? kTextOff : kText;
            float x = row.x + 24.0f;
            x += c.Text(x, row.Middle(), setting.label, 31.0f, text);
            if (OnlyThisGame(setting))
                x += 18.0f + c.Text(x + 18.0f, row.Middle() + 3.0f, "this game", 20.0f, accent);
            const bool acts = selected && mouseInside;
            if (setting.keys != nullptr)
                DrawKeys(c, setting, row, x);
            else if (!setting.action)
                DrawValue(c, l, setting, row, acts || selected, off, text, accent);
            if (mouseInside && c.Clicked(row))
            {
                if (!selected)
                    clicked = me;
                else if (setting.keys != nullptr || setting.action)
                    MenuKit::Push(Key::Accept);
            }
        }
        c.Unclip();
        if (clicked >= 0)
            SelectSetting(clicked);
        if (mouseInside && ImGui::GetIO().MouseWheel != 0.0f)
            SelectSetting(std::clamp(tab.selected + (ImGui::GetIO().MouseWheel > 0.0f ? -1 : 1), 0, index - 1));
    }

    // A row in the details that can be selected: a key slot, an answer.
    bool DetailRow(const Canvas& c, const Rect& rect, const std::string& text, bool selected, ImU32 color, ImU32 accent)
    {
        if (selected)
            c.Selection(rect, accent);
        else
            c.Frame(rect, Color(0x242424), 2.0f, 12.0f);
        c.Text(rect.x + 24.0f, rect.Middle(), text, 28.0f, color);
        return c.Clicked(rect);
    }

    void DrawPending(const Canvas& c, const Rect& d, ImU32 accent)
    {
        float y = d.y;
        c.Text(d.x, y + 26.0f, "Key in use", 44.0f, kWhite);
        y += 66.0f;
        std::string text = std::string(TokenText(g_pending.input)) + " is already used by ";
        for (size_t i = 0; i < g_pending.clashes.size(); i++)
            text += (i == 0 ? "" : i + 1 == g_pending.clashes.size() ? " and " : ", ") + ActionText(*g_pending.clashes[i]);
        text += ". Pressed then, the game may act on only one of them.";
        y += c.Paragraph(d.x, y, d.w, text, 27.0f, 39.0f, Color(0xB9B9B9)) + 26.0f;
        const std::string answers[] = { "Use it for " + Lower(DisplayName(g_pending.binding->name, "Veh")) + " instead", "Cancel" };
        for (int i = 0; i < 2; i++, y += 78.0f)
        {
            const bool selected = g_pending.answer == i;
            if (DetailRow(c, { d.x, y, d.w, 66.0f }, answers[i], selected, selected ? kWhite : Color(0xCFCFCF), accent))
            {
                AnswerPending(i == 0);
                return;
            }
        }
    }

    void DrawDetails(const Canvas& c, const Rect& d, ImU32 accent)
    {
        if (g_pending.binding != nullptr)
        {
            DrawPending(c, d, accent);
            return;
        }
        Setting& setting = Current();
        const Setting* missing = Missing(setting);

        // The facts at the bottom: what is true of the setting now.
        struct Fact { std::string text, strong; };
        std::vector<Fact> facts;
        if (missing != nullptr)
            facts.push_back({ "Not in use:", "turn on " + Lower(missing->label) + " first" });
        if (setting.number != nullptr)
            facts.push_back({ "Default:", NumberText(setting, setting.number->DefaultValue) });
        if (*setting.when != 0)
            facts.push_back({ "Takes effect", setting.when });
        if (*setting.fixed != 0)
            facts.push_back({ setting.fixed, "" });
        else
            facts.push_back({ "Applies to", OnlyThisGame(setting) ? g_host->GameTitle() + " only" : "all games" });
        const float factsHeight = 20.0f + 36.0f * float(facts.size());
        const float bottom = d.Bottom() - factsHeight;
        c.Fill({ d.x, bottom, d.w, 2.0f }, Color(0x2C2C2C));
        for (size_t i = 0; i < facts.size(); i++)
        {
            const float middle = bottom + 34.0f + 36.0f * float(i);
            const float width = c.Text(d.x, middle, facts[i].text, 24.0f, Color(0x9A9A9A), false);
            c.Text(d.x + width + 7.0f, middle, facts[i].strong, 24.0f, Color(0xE2E2E2));
        }

        float y = d.y;
        c.Clip({ d.x, d.y, d.w, bottom - d.y });
        c.Text(d.x, y + 26.0f, setting.label, 44.0f, kWhite);
        y += 66.0f;
        // A small window has no room for the description beside all the keys.
        const float slotsHeight = 26.0f + 56.0f * float(setting.slots);
        if (setting.keys == nullptr || c.Paragraph(d.x, y, d.w, setting.text, 27.0f, 39.0f, 0) + slotsHeight < bottom - y)
            y += c.Paragraph(d.x, y, d.w, setting.text, 27.0f, 39.0f, Color(0xB9B9B9));
        else
            y -= 14.0f;

        if (setting.keys != nullptr)
        {
            const std::vector<std::string> keys = KeysOf(setting);
            const bool capturing = Capturing();
            const float gap = c.height < 900.0f ? 8.0f : 12.0f;
            const float height = std::min(66.0f, (bottom - y - 26.0f) / float(setting.slots) - gap);
            y += 26.0f;
            for (int slot = 0; slot < setting.slots; slot++, y += height + gap)
            {
                const bool empty = slot >= int(keys.size()), selected = slot == g_slot, waiting = selected && capturing;
                const std::string text = waiting ? (c.height < 900.0f ? "Press a key\u2026" : "Press a key or mouse button\u2026") : empty ? "Not set" : TokenText(keys[size_t(slot)]);
                const Rect rect{ d.x, y, d.w, height };
                const bool clicked = DetailRow(c, rect, text, selected, waiting ? accent : selected ? kWhite : empty ? Color(0x6A6A6A) : Color(0xCFCFCF), accent);
                if (capturing)
                    continue;
                if (clicked && Usable(setting))
                {
                    g_slot = std::min(slot, int(keys.size()));
                    StartCapture(setting);
                }
                else if (!empty && c.Clicked(rect, ImGuiMouseButton_Right))
                    ClearSlot(setting, slot);
            }
        }

        // The picture and the options, as far as there is room; the options matter more.
        constexpr float kOption = 43.0f;
        const float optionsHeight = 22.0f + kOption * float(setting.options.size());
        const float pictureHeight = std::floor(d.w * 230.0f / 752.0f);
        const bool optionsFit = !setting.options.empty() && y + optionsHeight <= bottom;
        const float picture = 24.0f + pictureHeight;
        if (setting.picture != SettingsPictures::Picture::None && y + picture + (optionsFit ? optionsHeight : 0.0f) <= bottom)
        {
            SettingsPictures::Draw(c, { d.x, y + 24.0f, d.w, pictureHeight }, setting.picture, setting.get(false), accent);
            y += picture;
        }
        if (optionsFit)
        {
            y += 22.0f;
            const int current = setting.get(false), standard = setting.get(true);
            int clicked = -1;
            for (int i = 0; i < int(setting.options.size()); i++, y += kOption)
            {
                const Option& option = setting.options[size_t(i)];
                const Rect rect{ d.x, y, d.w, kOption };
                const bool on = i == current;
                c.Dot(d.x + 6.5f, rect.Middle(), 13.0f, on ? accent : Color(0x4B4B4B));
                float x = d.x + 31.0f;
                x += c.Text(x, rect.Middle(), option.name, 27.0f, on ? kWhite : c.Hovered(rect) ? Color(0xC8C8C8) : kText) + 18.0f;
                const float noteWidth = c.TextWidth(option.note, 24.0f, false);
                const float defaultWidth = i == standard ? c.TextWidth("default", 22.0f, false) + 18.0f : 0.0f;
                if (x + noteWidth + defaultWidth <= d.Right())
                    c.Text(x, rect.Middle() + 1.0f, option.note, 24.0f, Color(0x8F8F8F), false);
                if (i == standard)
                    c.TextRight(d.Right(), rect.Middle() + 1.0f, "default", 22.0f, Color(0x8F8F8F), false);
                if (c.Clicked(rect))
                    clicked = i;
            }
            if (clicked >= 0 && Usable(setting))
                SetOption(setting, clicked);
        }
        c.Unclip();
    }

    void DrawFooter(const Canvas& c, const Layout& l, ImU32 accent)
    {
        const Setting& setting = Current();
        std::vector<MenuKit::Hint> hints;
        if (Capturing())
            hints.push_back({ Key::Back, "B", "Esc", "Cancel" });
        else if (g_pending.binding != nullptr)
            hints = { { Key::Accept, "A", "Enter", "Select" }, { Key::Back, "B", "Esc", "Cancel" } };
        else if (g_slot >= 0)
        {
            hints.push_back({ Key::Accept, "A", "Enter", "Assign" });
            if (setting.binding != nullptr)
                hints.push_back({ Key::Default, "X", "Del", "Clear" });
            else
                hints.push_back({ Key::Default, "X", "Del", "Default" });
            hints.push_back({ Key::Back, "B", "Esc", "Back" });
        }
        else
        {
            if (setting.keys != nullptr)
                hints.push_back({ Key::Accept, "A", "Enter", "Change keys" });
            else if (setting.action)
                hints.push_back({ Key::Accept, "A", "Enter", "Reset" });
            else
                hints.push_back({ Key::Right, "LR", "\u2190 \u2192", "Change" });
            if (!setting.action)
                hints.push_back({ Key::Default, "X", "Del", "Default" });
            if (setting.PerGame() && !g_host->Game().key.empty())
                hints.push_back({ Key::Scope, "Y", "Tab", OnlyThisGame(setting) ? "Use for all games" : "Only this game" });
            hints.push_back({ Key::Back, "B", "Esc", g_host->InGame() ? "Back" : "Launcher" });
        }
        c.Text(l.margin, l.footer, g_status, 23.0f, accent);
        MenuKit::Hints(c, c.width - l.margin, l.footer, hints);
    }
}

void SettingsMenu::SetHost(Host* host)
{
    g_host = host;
}

bool SettingsMenu::IsOpen()
{
    return g_open.load(std::memory_order_relaxed);
}

void SettingsMenu::SetOpen(bool open)
{
    if (g_host == nullptr || g_open.exchange(open) == open)
        return;
    if (open)
    {
        MenuKit::Reset();
        g_opened = true;
    }
    else
    {
        CancelCapture();
        g_host->Closed();
    }
    LOGF_UTILITY("PC settings {}", open ? "opened" : "closed");
}

void SettingsMenu::ShowTab(std::string_view name)
{
    static constexpr std::string_view kNames[] = { "Graphics", "Keyboard", "Mouse & gyro", "General" }; // as in Build
    for (size_t tab = 0; tab < std::size(kNames); tab++)
    {
        const std::string_view tabName = kNames[tab];
        if (!name.empty() && name.size() <= tabName.size() && std::equal(name.begin(), name.end(), tabName.begin(),
            [](char a, char b) { return tolower(static_cast<unsigned char>(a)) == tolower(static_cast<unsigned char>(b)); }))
        {
            g_selectTab = int(tab);
            return;
        }
    }
}

void SettingsMenu::Press(const std::string& input)
{
    {
        std::lock_guard lock(g_captureMutex);
        if (g_capture.active && input != "back")
        {
            g_capture.result = input;
            return;
        }
    }
    MenuKit::PushNamed(input);
}

bool SettingsMenu::OnSDLEvent(const SDL_Event* event)
{
    if (!IsOpen())
    {
        if (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_MOUSE_BUTTON_DOWN)
            MenuKit::SetUsingPad(false);
        return false;
    }
    {
        std::lock_guard lock(g_captureMutex);
        if (g_capture.active)
        {
            std::string& result = g_capture.result;
            const bool done = !result.empty();
            switch (event->type)
            {
            case SDL_EVENT_KEY_DOWN:
                if (event->key.repeat || done)
                    return true;
                if (event->key.key == SDLK_ESCAPE)
                    g_capture = Capture{};
                else if (g_capture.keyName)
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
                    if (event->button.button == kButtons[i] && !g_capture.keyName && !done)
                        result = fmt::format("Mouse{}", i + 1);
                return true;
            }
            case SDL_EVENT_MOUSE_WHEEL:
                if (!g_capture.keyName && !done && event->wheel.y != 0.0f)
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
    // Alt+Enter and the like stay the window's.
    if (event->type == SDL_EVENT_KEY_DOWN && (event->key.mod & (SDL_KMOD_ALT | SDL_KMOD_CTRL | SDL_KMOD_GUI)) == 0)
        return MenuKit::OnKeyDown(event->key.key, event->key.repeat);
    return false;
}

void SettingsMenu::Draw(const ImVec2& window, float pixels)
{
    if (!IsOpen())
        return;
    const int64_t now = NowNs();
    if (g_opened.exchange(false))
    {
        Build();
        g_pending = Pending{};
        g_frameNs = now;
        SelectTab(0);
    }
    if (const int tab = g_selectTab.exchange(-1); tab >= 0)
        SelectTab(tab);
    const float seconds = std::clamp(float(double(now - g_frameNs) * 1e-9), 0.0f, 0.1f);
    g_frameNs = now;

    FinishCapture();
    for (const Key key : MenuKit::TakeKeys())
    {
        OnKey(key);
        if (!IsOpen())
            return;
    }

    const PlayedGame game = g_host->Game();
    const ImU32 accent = Color(game.accent);
    const Canvas c = Canvas::Make(ImGui::GetBackgroundDrawList(), window, pixels, std::clamp(float(Config::MenuScale), 0.5f, 2.0f));
    const Layout l = LayOut(c);
    c.list->AddRectFilled(ImVec2(0.0f, 0.0f), window, IM_COL32_BLACK);
    if (!l.compact)
    {
        c.Text(l.margin, 64.0f, "PC settings", 24.0f, kDim);
        c.TextRight(c.width - l.margin, 64.0f, g_host->GameTitle(), 24.0f, accent);
    }
    DrawTabs(c, l, accent);
    c.Rule(l.top, game.rainbow);
    DrawList(c, l, accent, seconds);
    DrawDetails(c, l.details, accent);
    c.Rule(l.bottom, game.rainbow);
    DrawFooter(c, l, accent);
}
