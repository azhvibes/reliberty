#pragma once

#include <user/config.h>
#include <user/played_game.h>
#include <string>
#include <string_view>

struct ImVec2;
union SDL_Event;

// PC settings: the full-screen menu with the host's settings, the same in the game (Pause > Game > PC
// settings, user/game_menu_settings.h) and in the launcher (src/launcher). Tabs: Graphics, Keyboard
// (every keyboard / mouse binding, [KeyboardMouse] Key_*), Mouse & gyro, General. Changes apply at once
// and are saved. A setting is the same in all games until the player makes it "only this game"
// (Config::SetGame).
namespace SettingsMenu
{
    // The program that shows the menu.
    class Host
    {
    public:
        virtual ~Host() = default;
        virtual PlayedGame Game() = 0; // whose settings are shown; its key is empty when there is none
        virtual std::string GameTitle() { return Game().title; }
        virtual bool InGame() = 0;
        virtual bool ScreenSize(int& width, int& height) = 0; // in pixels
        virtual void Changed(const IConfigDef* def) = 0;      // the value in effect changed
        virtual void SetBinding(ConfigDef<std::string>* def, const std::string& value) = 0;
        virtual void Save() = 0;
        virtual void Closed() {}
    };
    void SetHost(Host* host);

    bool IsOpen();
    void SetOpen(bool open);
    // Switches to the tab with this name (any case, a prefix will do).
    void ShowTab(std::string_view name);

    // Before imgui sees the event: the menu's keys, and a key or mouse button being assigned. True when
    // the event was taken. Any thread.
    bool OnSDLEvent(const SDL_Event* event);
    // For tests: a key of the menu by its name (MenuKit::PushNamed), or, while a key is being assigned,
    // the input to assign ("Space", "Mouse1", ...).
    void Press(const std::string& input);

    // Between ImGui's NewFrame and Render, on its background. pixels: per unit of `window`.
    void Draw(const ImVec2& window, float pixels);
}
