// reliberty: the launcher. Lists the games installed beside it, one tab each, with Start, PC settings
// (the same menu as in the game, ui/settings_menu.h) and Exit. With a single game it starts that one
// right away, unless [Launcher] ShowLauncher = "Always" or --launcher.
//
// A program of its own, without any game code: reliberty-builder ships it ready to run.

#include "art.h"
#include "games.h"

#include <debugging/debug_options.h>
#include <os/logger.h>
#include <os/file_writer.h>
#include <os/process.h>
#include <reports/crash_report.h>
#include <ui/menu_kit.h>
#include <ui/settings_menu.h>
#include <user/config.h>
#include <user/paths.h>

#include <SDL3/SDL.h>
#include <backends/imgui_impl_sdl3.h>
#include <backends/imgui_impl_sdlrenderer3.h>
#include <imgui.h>
#include <xbox.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <shellscalingapi.h>
#else
#include <sys/resource.h>
#endif

// Found by reliberty-builder, which must not mistake an older reliberty (GTA IV's own executable then)
// for the launcher.
extern "C" __attribute__((used)) const char g_relibertyLauncherMarker[] = "reliberty-launcher-marker";

// Found by the crash handler of the games, which must not give --crash-report to a launcher that does not
// know it: that one would start the game again. kWindowMarker1 and 2 (reports/crash_report.h).
extern "C" __attribute__((used)) const char g_relibertyCrashWindowMarker[] = "reliberty-launcher-shows-crash-reports";

namespace
{
    using MenuKit::Canvas;
    using MenuKit::Color;
    using MenuKit::Key;
    using MenuKit::Rect;

    SDL_Window* g_window = nullptr;
    SDL_Renderer* g_renderer = nullptr;
    std::vector<InstalledGame> g_games;
    int g_selected = 0;
    int g_option = 0;
    std::string g_status;
    bool g_starting = false, g_quit = false, g_animating = false;
    float g_strip = -1.0f; // how far the tabs are scrolled

    std::filesystem::path g_crash; // --crash-report: the folder of a run that crashed

    enum Option { kStart, kSettings, kExit, kOpenReport };
    std::vector<std::pair<Option, const char*>> Options()
    {
        if (!g_crash.empty() && g_games.empty())
            return { { kOpenReport, "Open the report's folder" }, { kExit, "Close" } };
        if (!g_crash.empty())
            return { { kOpenReport, "Open the report's folder" }, { kStart, "Start the game again" }, { kExit, "Close" } };
        if (g_games.empty())
            return { { kExit, "Exit" } };
        return { { kStart, "Start" }, { kSettings, "PC settings" }, { kExit, "Exit" } };
    }

    // Artwork: one picture per game, whatever its region, read in a thread and faded in when it is there.

    struct Artwork
    {
        SDL_Texture* texture = nullptr;
        float width = 0.0f, height = 0.0f;
        float alpha = 0.0f;
    };
    std::map<std::string, Artwork> g_art;
    std::mutex g_artMutex;
    std::vector<std::pair<std::string, std::optional<Art::Picture>>> g_artLoaded; // empty: there is none

    // The launcher fades in as a whole once the selected game's picture is there, or is known to be
    // missing, or takes too long.
    float g_appear = 0.0f;
    bool g_appearing = false;
    constexpr float kFade = 0.45f; // seconds, also between two pictures
    constexpr auto kArtTimeout = std::chrono::milliseconds(2000);

    // "tlad" of "tlad-eu".
    std::string ArtName(const InstalledGame& game)
    {
        return game.game.key.substr(0, game.game.key.find('-'));
    }

    void LoadArt(int height)
    {
        // The selected game's first.
        std::vector<InstalledGame> games = g_games;
        std::rotate(games.begin(), games.begin() + g_selected, games.begin() + g_selected + 1);
        std::thread([games = std::move(games), height]
        {
            std::map<std::string, bool> done;
            for (const InstalledGame& game : games)
            {
                const std::string name = ArtName(game);
                if (done[name])
                    continue;
                const auto start = std::chrono::steady_clock::now();
                std::optional<Art::Picture> picture = Art::Load(FindFilesOf(game), game.game.key, height);
                LOGF_UTILITY("picture of {}: {} ({} ms)", game.game.key, picture ? "loaded" : "not found",
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
                done[name] = picture.has_value();
                {
                    std::lock_guard lock(g_artMutex);
                    g_artLoaded.emplace_back(name, std::move(picture));
                }
                SDL_Event wake{};
                wake.type = SDL_EVENT_USER;
                SDL_PushEvent(&wake);
            }
        }).detach();
    }

    void UploadArt()
    {
        std::vector<std::pair<std::string, std::optional<Art::Picture>>> loaded;
        {
            std::lock_guard lock(g_artMutex);
            loaded.swap(g_artLoaded);
        }
        for (const auto& [name, picture] : loaded)
        {
            const bool first = !g_appearing && name == ArtName(g_games[size_t(g_selected)]);
            g_appearing |= first;
            if (!picture)
                continue;
            SDL_Texture* texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, picture->width, picture->height);
            if (texture == nullptr)
                continue;
            SDL_UpdateTexture(texture, nullptr, picture->pixels.data(), picture->width * 4);
            SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
            g_art[name] = { texture, float(picture->width), float(picture->height), first ? 1.0f : 0.0f };
        }
    }

    // The picture at the window's right, `height` high, fading into the black at its left.
    void DrawPicture(const Canvas& c, const Artwork& art, float top, float height, float alpha)
    {
        const float width = height * art.width / art.height, right = (c.window.x - c.origin.x) / c.scale, left = right - width;
        const ImVec2 from = c.At(left, top), to = c.At(right, top + height);
        const auto column = [&](float u) { return from.x + (to.x - from.x) * u; };
        const auto shade = [&](float a) { return IM_COL32(255, 255, 255, int(a * alpha * 255.0f + 0.5f)); };
        c.list->PushTextureID(ImTextureID(art.texture));
        for (const auto& [u0, u1, a0, a1] : { std::array{ 0.03f, 0.42f, 0.0f, 1.0f }, std::array{ 0.42f, 1.0f, 1.0f, 1.0f } })
        {
            c.list->PrimReserve(6, 4);
            const ImDrawIdx first = ImDrawIdx(c.list->_VtxCurrentIdx);
            for (const int i : { 0, 1, 2, 0, 2, 3 })
                c.list->PrimWriteIdx(ImDrawIdx(first + i));
            c.list->PrimWriteVtx(ImVec2(column(u0), from.y), ImVec2(u0, 0.0f), shade(a0));
            c.list->PrimWriteVtx(ImVec2(column(u1), from.y), ImVec2(u1, 0.0f), shade(a1));
            c.list->PrimWriteVtx(ImVec2(column(u1), to.y), ImVec2(u1, 1.0f), shade(a1));
            c.list->PrimWriteVtx(ImVec2(column(u0), to.y), ImVec2(u0, 1.0f), shade(a0));
        }
        c.list->PopTextureID();
    }

    // One picture fades out while the other fades in.
    void DrawArt(const Canvas& c, float top, float height, float seconds)
    {
        const std::string current = g_games.empty() ? "" : ArtName(g_games[size_t(g_selected)]);
        for (auto& [name, art] : g_art)
        {
            const float target = name == current ? 1.0f : 0.0f, step = seconds / kFade;
            art.alpha = target > art.alpha ? std::min(target, art.alpha + step) : std::max(target, art.alpha - step);
            g_animating |= art.alpha != target;
            if (art.alpha > 0.0f)
                DrawPicture(c, art, top, height, art.alpha * art.alpha * (3.0f - 2.0f * art.alpha));
        }
    }

    // PC settings in the launcher: nothing runs, so changes are only saved; the launcher's own window
    // follows the display mode the games share.
    class LauncherHost final : public SettingsMenu::Host
    {
    public:
        PlayedGame Game() override { return g_games[size_t(g_selected)].game; }
        std::string GameTitle() override { return g_games[size_t(g_selected)].title; }
        bool InGame() override { return false; }
        bool ScreenSize(int& width, int& height) override
        {
            const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(g_window));
            if (mode == nullptr)
                return false;
            width = int(std::lround(float(mode->w) * mode->pixel_density));
            height = int(std::lround(float(mode->h) * mode->pixel_density));
            return true;
        }
        void Changed(const IConfigDef* def) override
        {
            if (def == &Config::Fullscreen && !Config::Fullscreen.IsGameOnly())
                SDL_SetWindowFullscreen(g_window, Config::Fullscreen);
        }
        void SetBinding(ConfigDef<std::string>* def, const std::string& value) override { *def = value; }
        void Save() override { Config::Save(); }
    } g_host;

    // Controllers

    std::vector<SDL_Gamepad*> g_pads;
    uint16_t g_testButtons = 0; // held for one frame, from ReadTestInput

    void ReadPads()
    {
        static constexpr std::pair<SDL_GamepadButton, uint16_t> kButtons[] =
        {
            { SDL_GAMEPAD_BUTTON_DPAD_UP, XAMINPUT_GAMEPAD_DPAD_UP }, { SDL_GAMEPAD_BUTTON_DPAD_DOWN, XAMINPUT_GAMEPAD_DPAD_DOWN },
            { SDL_GAMEPAD_BUTTON_DPAD_LEFT, XAMINPUT_GAMEPAD_DPAD_LEFT }, { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, XAMINPUT_GAMEPAD_DPAD_RIGHT },
            { SDL_GAMEPAD_BUTTON_SOUTH, XAMINPUT_GAMEPAD_A }, { SDL_GAMEPAD_BUTTON_EAST, XAMINPUT_GAMEPAD_B },
            { SDL_GAMEPAD_BUTTON_WEST, XAMINPUT_GAMEPAD_X }, { SDL_GAMEPAD_BUTTON_NORTH, XAMINPUT_GAMEPAD_Y },
            { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, XAMINPUT_GAMEPAD_LEFT_SHOULDER }, { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, XAMINPUT_GAMEPAD_RIGHT_SHOULDER },
            { SDL_GAMEPAD_BUTTON_BACK, XAMINPUT_GAMEPAD_BACK },
        };
        uint16_t buttons = std::exchange(g_testButtons, uint16_t(0));
        float x = 0.0f, y = 0.0f;
        for (SDL_Gamepad* pad : g_pads)
        {
            for (const auto& [button, bit] : kButtons)
                if (SDL_GetGamepadButton(pad, button))
                    buttons |= bit;
            const float px = float(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX)) / 32767.0f, py = float(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY)) / 32767.0f;
            if (std::hypot(px, py) > std::hypot(x, y))
            {
                x = px;
                y = -py;
            }
        }
        const auto playStation = [](SDL_Gamepad* pad)
        {
            const SDL_GamepadType type = SDL_GetGamepadType(pad);
            return type == SDL_GAMEPAD_TYPE_PS3 || type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5;
        };
        MenuKit::SetPlayStationPad(Config::ButtonPrompts == EButtonPrompts::PlayStation ||
            (Config::ButtonPrompts != EButtonPrompts::Xbox && !g_pads.empty() && std::all_of(g_pads.begin(), g_pads.end(), playStation)));
        MenuKit::SetPad(buttons, x, y);
    }

    // Testing aid (dev builds): the live file `launcher` holds one input a line: a menu key (up, accept,
    // next...; in PC settings also the input to assign), pad <button bits in hex>, move <x> <y> or
    // click <x> <y> in the window. True when there was one.
    bool ReadTestInput()
    {
        if constexpr (!Debug::kEnabled)
            return false;
        static std::vector<std::string> s_lines;
        if (s_lines.empty())
        {
            const std::filesystem::path path = Debug::Live("launcher");
            std::ifstream in(path);
            for (std::string line; std::getline(in, line);)
                s_lines.push_back(line);
            in.close();
            std::error_code ec;
            std::filesystem::remove(path, ec);
            if (s_lines.empty())
                return false;
        }
        const std::string line = s_lines.front();
        s_lines.erase(s_lines.begin());
        float x = 0.0f, y = 0.0f;
        unsigned buttons = 0;
        const bool click = sscanf(line.c_str(), "click %f %f", &x, &y) == 2;
        if (click || sscanf(line.c_str(), "move %f %f", &x, &y) == 2)
        {
            SDL_Event event{};
            event.motion = { .type = SDL_EVENT_MOUSE_MOTION, .windowID = SDL_GetWindowID(g_window), .x = x, .y = y };
            SDL_PushEvent(&event);
            for (int i = 0; click && i < 2; i++)
            {
                event = {};
                event.button = { .type = i == 0 ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP, .windowID = SDL_GetWindowID(g_window),
                    .button = SDL_BUTTON_LEFT, .down = i == 0, .clicks = 1, .x = x, .y = y };
                SDL_PushEvent(&event);
            }
        }
        else if (sscanf(line.c_str(), "pad %x", &buttons) == 1)
            g_testButtons = uint16_t(buttons);
        else if (SettingsMenu::IsOpen())
            SettingsMenu::Press(line);
        else
            MenuKit::PushNamed(line);
        return true;
    }

    void SelectGame(int index)
    {
        g_selected = index;
        g_status.clear();
    }

    void Pick()
    {
        switch (Options()[size_t(g_option)].first)
        {
        case kStart:
            g_starting = true;
            break;
        case kSettings:
            Config::SetGame(g_games[size_t(g_selected)].game.key);
            SettingsMenu::SetOpen(true);
            break;
        case kExit:
            g_quit = true;
            break;
        case kOpenReport:
        {
            const std::u8string path = g_crash.generic_u8string();
            std::string url = path.starts_with(u8'/') ? "file://" : "file:///";
            for (const char8_t c : path)
            {
                const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("/:-_.~", char(c)) != nullptr;
                url += plain ? std::string(1, char(c)) : fmt::format("%{:02X}", unsigned(c));
            }
            g_status = SDL_OpenURL(url.c_str()) ? "" : "No file manager to open it with";
            break;
        }
        }
    }

    void OnKey(Key key)
    {
        const int options = int(Options().size()), games = g_crash.empty() ? int(g_games.size()) : 1;
        switch (key)
        {
        case Key::Up:     g_option = (g_option + options - 1) % options; break;
        case Key::Down:   g_option = (g_option + 1) % options; break;
        case Key::Left:
        case Key::PrevTab:
            if (games > 1)
                SelectGame((g_selected + games - 1) % games);
            break;
        case Key::Right:
        case Key::NextTab:
            if (games > 1)
                SelectGame((g_selected + 1) % games);
            break;
        case Key::Accept: Pick(); break;
        case Key::Back:   g_option = options - 1; break; // Exit, for Accept to confirm
        default: break;
        }
    }

    void DrawTabs(const Canvas& c, float margin, float middle, ImU32 accent, float seconds)
    {
        constexpr float kSize = 46.0f, kGap = 48.0f, kRegionSize = 24.0f, kFade = 220.0f, kButtonGap = 32.0f;
        float left = margin, right = c.width - margin;
        if (g_games.size() > 1)
        {
            const float leftWidth = c.Button(left, middle, "LB", "Q"), rightWidth = c.Button(0.0f, 0.0f, "RB", "E", false);
            c.Button(right - rightWidth, middle, "RB", "E");
            if (c.Clicked({ left, middle - 24.0f, leftWidth, 48.0f }))
                MenuKit::Push(Key::PrevTab);
            if (c.Clicked({ right - rightWidth, middle - 24.0f, rightWidth, 48.0f }))
                MenuKit::Push(Key::NextTab);
            left += leftWidth + kButtonGap;
            right -= rightWidth + kButtonGap;
        }

        const float room = right - left;
        std::vector<Rect> tabs;
        float total = 0.0f;
        for (const InstalledGame& game : g_games)
        {
            const float width = c.TextWidth(game.game.title, kSize) + (game.showRegion ? 12.0f + c.TextWidth(game.game.region, kRegionSize) : 0.0f);
            tabs.push_back({ total, middle - 32.0f, width, 64.0f });
            total += width + kGap;
        }
        total -= kGap;

        // The selected tab is kept in the middle as far as there are tabs beside it.
        const Rect& selected = tabs[size_t(g_selected)];
        const float target = total <= room ? 0.0f : std::clamp(selected.x + (selected.w - room) * 0.5f, 0.0f, total - room);
        g_strip = g_strip < 0.0f ? target : target + (g_strip - target) * std::exp(-seconds * 18.0f);
        if (std::fabs(g_strip - target) < 0.5f)
            g_strip = target;
        g_animating |= g_strip != target;

        const Rect view{ left, middle - 32.0f, room, 64.0f };
        const int first = c.VertexCount();
        c.Clip(view);
        for (size_t i = 0; i < tabs.size(); i++)
        {
            const InstalledGame& game = g_games[i];
            Rect tab = tabs[i];
            tab.x += left - g_strip;
            const bool on = int(i) == g_selected, hovered = c.Hovered(tab) && c.Hovered(view);
            const float width = c.Text(tab.x, middle, game.game.title, kSize, on ? accent : Color(hovered ? 0xC8C8C8 : 0x8A8A8A));
            if (game.showRegion)
                c.Text(tab.x + width + 12.0f, middle + 6.0f, game.game.region, kRegionSize, Color(on ? 0xC8C8C8 : 0x6F6F6F));
            if (hovered && c.Clicked(tab))
                SelectGame(int(i));
        }
        c.Unclip();
        // More tabs at a side: they fade out there, the further the more is hidden.
        c.Fade(first, left, right, std::min(kFade, g_strip), std::min(kFade, std::max(0.0f, total - room - g_strip)));
    }

    void DrawOptions(const Canvas& c, float margin, float top, ImU32 accent)
    {
        const auto options = Options();
        const bool mouseMoved = ImGui::GetIO().MouseDelta.x != 0.0f || ImGui::GetIO().MouseDelta.y != 0.0f;
        for (size_t i = 0; i < options.size(); i++)
        {
            const Rect row{ margin - 24.0f, top + 54.0f * float(i), 540.0f, 54.0f };
            const bool clicked = c.Clicked(row);
            if ((mouseMoved && c.Hovered(row)) || clicked)
                g_option = int(i);
            c.Text(margin, row.Middle(), options[i].second, 44.0f, g_option == int(i) ? accent : Color(0xA4A4A4));
            if (clicked)
                MenuKit::Push(Key::Accept);
        }
    }

    // --crash-report: instead of the launcher.
    void DrawCrash(const Canvas& c)
    {
        const bool compact = c.height < 900.0f;
        const float margin = c.width < 1500.0f ? 56.0f : 96.0f, width = c.width - 2.0f * margin;
        const PlayedGame game = g_games.empty() ? PlayedGame{} : g_games[size_t(g_selected)].game;
        const ImU32 accent = Color(game.accent), text = Color(0xB9B9B9);

        c.Text(margin, compact ? 60.0f : 130.0f, (g_games.empty() ? "The game" : g_games[size_t(g_selected)].title) + " crashed", 46.0f, accent);
        const float top = compact ? 104.0f : 178.0f;
        c.Rule(top, game.rainbow);
        float y = top + 48.0f;
        y += c.Paragraph(margin, y, width, "A report of this run was saved in this folder:", 27.0f, 39.0f, text);
        const std::u8string folder = g_crash.u8string();
        const std::string path(folder.begin(), folder.end());
        c.Text(margin, y + 22.0f, path, std::min(27.0f, 27.0f * width / std::max(1.0f, c.TextWidth(path, 27.0f))), Color(0xFFFFFF));
        y += 62.0f;
        y += c.Paragraph(margin, y, width, "To have it looked at, put the folder in a zip file and attach it to an issue at "
            "github.com/azhvibes/reliberty/issues, with what you were doing when it happened. Nothing is sent by itself.", 27.0f, 39.0f, text);
        y += 18.0f;
        y += c.Paragraph(margin, y, width, std::filesystem::exists(g_crash / "crash.dmp") ?
            "It holds the log, the crash, your PC's hardware and system version and your settings. Your user name is taken out of the "
            "texts, but crash.dmp, a memory dump, can contain it; leave that file out if you mind." :
            "It holds the log, the crash, your PC's hardware and system version and your settings. Your user name is taken out.",
            27.0f, 39.0f, text);
        DrawOptions(c, margin, y + 30.0f, accent);

        const float footer = c.height - (compact ? 38.0f : 60.0f);
        c.Text(margin, footer, g_status, 23.0f, accent);
        MenuKit::Hints(c, c.width - margin, footer, { { Key::Down, "UD", "\u2191 \u2193", "Move" }, { Key::Accept, "A", "Enter", "Select" } });
    }

    void DrawLauncher(const Canvas& c, float seconds)
    {
        const bool compact = c.height < 900.0f;
        const float margin = c.width < 1500.0f ? 56.0f : 96.0f;
        const float top = compact ? 104.0f : 178.0f, bottom = c.height - (compact ? 76.0f : 98.0f) - 3.0f;
        const PlayedGame game = g_games.empty() ? PlayedGame{} : g_games[size_t(g_selected)].game;
        const ImU32 accent = Color(game.accent);

        DrawArt(c, top + 3.0f, bottom - top - 3.0f, seconds);
        if (!compact)
        {
            c.Text(margin, 64.0f, "reliberty", 24.0f, Color(0x8A8A8A));
            if (g_games.size() > 1)
                c.TextRight(c.width - margin, 64.0f, std::to_string(g_selected + 1) + " of " + std::to_string(g_games.size()), 24.0f, Color(0x8A8A8A));
        }
        const float tabs = compact ? 60.0f : 130.0f;
        if (g_games.empty())
        {
            c.Text(margin, tabs, "No games yet", 46.0f, accent);
            c.Paragraph(c.width * 0.45f, top + 60.0f, c.width * 0.45f, "There is no game in this folder. Build one from your own Xbox 360 copy with reliberty-builder, "
                "and choose this folder to install it in.", 27.0f, 39.0f, Color(0xB9B9B9));
        }
        else
            DrawTabs(c, margin, tabs, accent, seconds);
        c.Rule(top, game.rainbow);
        c.Rule(bottom, game.rainbow);

        DrawOptions(c, margin, top + 44.0f, accent);

        const float footer = c.height - (compact ? 38.0f : 60.0f);
        c.Text(margin, footer, g_status, 23.0f, accent);
        MenuKit::Hints(c, c.width - margin, footer, { { Key::Down, "UD", "\u2191 \u2193", "Move" }, { Key::Accept, "A", "Enter", "Select" } });
    }

    void Appear(const Canvas& c, int first, float seconds)
    {
        static const auto s_start = std::chrono::steady_clock::now();
        if (g_games.empty() || std::chrono::steady_clock::now() - s_start > kArtTimeout)
            g_appearing = true;
        if (g_appear >= 1.0f)
            return;
        const float alpha = g_appear * g_appear * (3.0f - 2.0f * g_appear);
        for (int i = first; i < c.list->VtxBuffer.Size; i++)
        {
            ImU32& color = c.list->VtxBuffer[i].col;
            color = (color & ~IM_COL32_A_MASK) | (ImU32(float(color >> IM_COL32_A_SHIFT) * alpha + 0.5f) << IM_COL32_A_SHIFT);
        }
        if (g_appearing)
            g_appear = std::min(1.0f, g_appear + seconds / kFade);
        g_animating = true;
    }

    void DrawStarting(const Canvas& c)
    {
        const std::string text = "Starting " + g_games[size_t(g_selected)].title + "\u2026";
        c.Text((c.width - c.TextWidth(text, 32.0f)) * 0.5f, c.height * 0.5f, text, 32.0f, Color(0x8A8A8A));
    }

    void OnEvent(const SDL_Event& event)
    {
        switch (event.type)
        {
        case SDL_EVENT_QUIT:
            g_quit = true;
            return;
        case SDL_EVENT_GAMEPAD_ADDED:
            if (SDL_Gamepad* pad = SDL_OpenGamepad(event.gdevice.which))
                g_pads.push_back(pad);
            return;
        case SDL_EVENT_GAMEPAD_REMOVED:
            std::erase_if(g_pads, [&](SDL_Gamepad* pad)
            {
                if (SDL_GetGamepadID(pad) != event.gdevice.which)
                    return false;
                SDL_CloseGamepad(pad);
                return true;
            });
            return;
        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            SDL_ShowCursor();
            break;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            SDL_HideCursor();
            break;
        }
        if (SettingsMenu::OnSDLEvent(&event))
            return;
        if (event.type == SDL_EVENT_KEY_DOWN && (event.key.mod & (SDL_KMOD_ALT | SDL_KMOD_CTRL | SDL_KMOD_GUI)) == 0)
            MenuKit::OnKeyDown(event.key.key, event.key.repeat);
        ImGui_ImplSDL3_ProcessEvent(&event);
    }

    bool OpenWindow(const char* videoDriver)
    {
#ifdef __linux__
        SDL_SetHint("SDL_APP_ID", "reliberty");
#endif
        if (videoDriver != nullptr)
            SDL_SetHint(SDL_HINT_VIDEO_DRIVER, videoDriver);
        bool video = SDL_InitSubSystem(SDL_INIT_VIDEO);
        if (!video && videoDriver != nullptr)
        {
            SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
            video = SDL_InitSubSystem(SDL_INIT_VIDEO);
        }
        if (!video)
            return false;
        SDL_InitSubSystem(SDL_INIT_GAMEPAD);

        SDL_WindowFlags flags = SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_RESIZABLE;
        if (Config::Fullscreen)
            flags |= SDL_WINDOW_FULLSCREEN;
        int count = 0;
        SDL_DisplayID display = SDL_GetPrimaryDisplay();
        if (SDL_DisplayID* displays = SDL_GetDisplays(&count))
        {
            if (Config::Monitor > 0 && Config::Monitor < count)
                display = displays[Config::Monitor];
            SDL_free(displays);
        }
        const SDL_PropertiesID properties = SDL_CreateProperties();
        SDL_SetStringProperty(properties, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "reliberty");
        SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
        SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
        SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, 1280);
        SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, 720);
        SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, Sint64(flags));
        g_window = SDL_CreateWindowWithProperties(properties);
        SDL_DestroyProperties(properties);
        if (g_window == nullptr)
            return false;
        SDL_SetWindowMinimumSize(g_window, 640, 360);
        g_renderer = SDL_CreateRenderer(g_window, nullptr);
        if (g_renderer == nullptr)
            return false;
        SDL_SetRenderVSync(g_renderer, 1);
        LOGF_UTILITY("launcher window: {} renderer", SDL_GetRendererName(g_renderer));

        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        io.Fonts->AddFontDefault();
        MenuKit::AddFonts(io.Fonts);
        return ImGui_ImplSDL3_InitForSDLRenderer(g_window, g_renderer) && ImGui_ImplSDLRenderer3_Init(g_renderer);
    }

    void Frame(float seconds)
    {
        UploadArt();
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        g_animating = false;

        const ImGuiIO& io = ImGui::GetIO();
        const float pixels = std::max(1.0f, io.DisplayFramebufferScale.x);
        if (!SettingsMenu::IsOpen() && !g_starting)
            for (const Key key : MenuKit::TakeKeys())
                if (!SettingsMenu::IsOpen() && !g_starting)
                    OnKey(key);
        if (SettingsMenu::IsOpen())
            SettingsMenu::Draw(io.DisplaySize, pixels);
        if (!SettingsMenu::IsOpen())
        {
            const Canvas canvas = Canvas::Make(ImGui::GetBackgroundDrawList(), io.DisplaySize, pixels, std::clamp(float(Config::MenuScale), 0.5f, 2.0f));
            if (g_starting)
                DrawStarting(canvas);
            else if (!g_crash.empty())
                DrawCrash(canvas);
            else
            {
                const int first = canvas.VertexCount();
                DrawLauncher(canvas, seconds);
                Appear(canvas, first, seconds);
            }
        }

        ImGui::Render();
        SDL_SetRenderScale(g_renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
        SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 255);
        SDL_RenderClear(g_renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), g_renderer);
#ifdef __linux__
        // SDL waits for the next frame without end when the Wayland compositor is gone (a gamescope session
        // that was closed): the launcher would stay, with a processor to itself. SIGALRM ends it.
        alarm(10);
        SDL_RenderPresent(g_renderer);
        alarm(0);
#else
        SDL_RenderPresent(g_renderer);
#endif
    }
}

int main(int argc, char* argv[])
{
#ifdef _WIN32
    SetProcessDpiAwareness(PROCESS_PER_MONITOR_DPI_AWARE);
#endif
    os::process::CheckConsole();
    os::logger::Init();

    bool show = false;
    const char* videoDriver = nullptr;
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--launcher") == 0)
            show = true;
        else if (strcmp(argv[i], "--sdl-video-driver") == 0 && i + 1 < argc)
            videoDriver = argv[++i];
        else if (strcmp(argv[i], "--crash-report") == 0 && i + 1 < argc)
        {
#ifdef _WIN32
            int count = 0;
            LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &count); // in any characters
            g_crash = wide != nullptr && i + 1 < count ? wide[i + 1] : L"";
            i++;
#else
            g_crash = argv[++i];
            // Started by the thread that crashed, which may have had a higher priority.
            setpriority(PRIO_PROCESS, 0, 0);
#endif
        }
    }

    Config::Load();
    g_games = FindInstalledGames(g_executableRoot);
    for (size_t i = 0; i < g_games.size(); i++)
    {
        LOGF_UTILITY("installed: {} ({})", g_games[i].title, g_games[i].game.key);
        if (g_games[i].game.key == Config::LastPlayed.Value)
            g_selected = int(i);
    }
    if (g_games.size() == 1 && !show && g_crash.empty() && Config::ShowLauncher != EShowLauncher::Always)
    {
        if (StartGame(g_games[0], argc, argv))
            return WaitForGame();
        g_status = "Could not start " + g_games[0].title;
    }

    if (!OpenWindow(videoDriver))
    {
        const std::string text = std::string("The launcher could not open its window: ") + SDL_GetError();
        fprintf(stderr, "%s\n", text.c_str());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "reliberty", text.c_str(), nullptr);
        return 1;
    }
    SettingsMenu::SetHost(&g_host);
    if (!g_games.empty())
    {
        int width = 0, height = 0;
        SDL_GetWindowSizeInPixels(g_window, &width, &height);
        LoadArt(std::clamp(height * 3 / 4, 480, 1200));
    }

    auto last = std::chrono::steady_clock::now();
    int settle = 3; // frames still to draw after something happened
    while (!g_quit)
    {
        // Nothing moves: waits for something to happen instead of drawing the same again.
        SDL_Event event;
        if (settle == 0 && SDL_WaitEventTimeout(&event, 250))
        {
            OnEvent(event);
            settle = 3;
        }
        while (SDL_PollEvent(&event))
        {
            OnEvent(event);
            settle = 3;
        }
        if (ReadTestInput())
            settle = 3;
        const bool wasSettings = SettingsMenu::IsOpen();
        ReadPads();
        const auto now = std::chrono::steady_clock::now();
        const float seconds = std::min(0.05f, std::chrono::duration<float>(now - last).count());
        last = now;
        if (settle > 0)
        {
            Frame(seconds);
            // The settings scroll and time out by themselves; a held direction repeats.
            const bool busy = g_animating || MenuKit::PadHeld() || SettingsMenu::IsOpen() || wasSettings;
            settle = busy ? 3 : settle - 1;
        }
        if (g_starting)
        {
            Frame(0.0f);
            if (StartGame(g_games[size_t(g_selected)], argc, argv))
            {
                SDL_DestroyWindow(g_window);
                const int code = WaitForGame();
                os::file_writer::Flush();
                std::_Exit(code);
            }
            g_starting = false;
            g_status = "Could not start " + g_games[size_t(g_selected)].title;
            settle = 3;
        }
    }
    SDL_DestroyWindow(g_window);
    SDL_Quit();
    os::file_writer::Flush();
    fflush(nullptr);
    std::_Exit(0); // the pictures may still be loading
}
