#include "game_menu_settings.h"

#include <chrono>
#include <iterator>
#include <game_info.h>
#include <kernel/io/rpf_overlay.h>
#include <kernel/memory.h>
#include <os/logger.h>
#include <ui/settings_menu.h>

namespace
{
    constexpr GameMenuSettings::Text kTexts[] =
    {
        { "RL_GFX", "PC settings" },
    };

    // Leaving the screen once the window has closed, after the menus' input grace time
    // (ImGuiMenu::BlocksInput: the button that closed it is still down). Jumping to the screen
    // does not redraw the game's menu list: it still shows the Game rows, and the game's A and B
    // act on those (A on "PC settings" jumps to the screen again, B does nothing). So the
    // current-screen global is set back to Game, which matches what the list shows.
    int64_t g_closedAtNs = -1;               // input thread only (Poll)
    constexpr int64_t kGraceNs = 450'000'000;

    int64_t NowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}

const GameMenuSettings::Text* GameMenuSettings::Texts(uint32_t* count)
{
    *count = uint32_t(std::size(kTexts));
    return kTexts;
}

void GameMenuSettings::Poll(int32_t currentScreen, int32_t settingsScreen, int32_t gameScreen)
{
    static int32_t s_previousScreen = -1;
    const bool onScreen = currentScreen == settingsScreen;
    if (onScreen && s_previousScreen != settingsScreen)
        SettingsMenu::SetOpen(true);
    else if (!onScreen && s_previousScreen == settingsScreen)
        SettingsMenu::SetOpen(false); // left some other way (the pause menu closed): the window goes too
    s_previousScreen = currentScreen;

    if (!onScreen || SettingsMenu::IsOpen())
    {
        g_closedAtNs = -1;
        return;
    }
    const int64_t now = NowNs();
    if (g_closedAtNs < 0)
        g_closedAtNs = now;
    if (now - g_closedAtNs < kGraceNs)
        return;
    LOGN("PC settings: back to the Game screen");
    *static_cast<uint32_t*>(g_memory.Translate(g_game.currentMenuScreen)) = ByteSwap(uint32_t(gameScreen));
    s_previousScreen = gameScreen;
    g_closedAtNs = -1;
}
