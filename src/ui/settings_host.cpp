#include "settings_host.h"
#include "game_window.h"
#include "imgui_menu.h"
#include "settings_menu.h"
#include <app.h>
#include <game_info.h>
#include <gpu/video.h>
#include <os/logger.h>
#include <patches/gta4_controls.h>
#include <user/config.h>
#include <user/played_game.h>
#include <atomic>
#include <mutex>

namespace
{
    std::atomic<bool> g_windowPending{ false };
    std::atomic<bool> g_savePending{ false };

    std::mutex g_playedMutex;
    PlayedGame g_played;

    void Play(int episode)
    {
        const PlayedGame game = PlayedGame::Of(g_game.id, episode);
        {
            std::lock_guard lock(g_playedMutex);
            g_played = game;
        }
        Config::SetGame(game.key);
        if (!game.key.empty() && Config::LastPlayed.Value != game.key)
        {
            Config::LastPlayed = game.key;
            g_savePending = true;
        }
    }

    // The settings that are not simply read where they are used.
    void Apply(const IConfigDef* def)
    {
        if (def == &Config::Fullscreen)
            g_windowPending = true;
        else if (def == &Config::ResolutionScale)
            Video::RequestResolutionScale(Config::ResolutionScale); // a window follows it (GameWindow)
        else if (def == &Config::AspectRatio)
            g_needsResize = true;
    }

    class GameHost final : public SettingsMenu::Host
    {
    public:
        PlayedGame Game() override
        {
            std::lock_guard lock(g_playedMutex);
            return g_played;
        }
        bool InGame() override { return true; }
        bool ScreenSize(int& width, int& height) override { return GameWindow::GetDesktopSize(&width, &height); }
        void Changed(const IConfigDef* def) override
        {
            LOGF_UTILITY("{}.{} = {}", def->GetSection(), def->GetName(), def->ToString());
            Apply(def);
        }
        void SetBinding(ConfigDef<std::string>* def, const std::string& value) override { GTA4Controls::SetBinding(def, value); }
        void Save() override { g_savePending = true; }
        void Closed() override { ImGuiMenu::NoteClosed(); }
    } g_host;
}

void SettingsHost::Init(int episode)
{
    SettingsMenu::SetHost(&g_host);
    Play(episode);
}

void SettingsHost::SetEpisode(int episode)
{
    App::s_episode = episode;
    if (PlayedGame::Of(g_game.id, episode).key == Config::GetGame())
        return;
    const float resolution = Config::ResolutionScale;
    const bool fullscreen = Config::Fullscreen;
    const EAspectRatio aspect = Config::AspectRatio;
    Play(episode);
    if (Config::ResolutionScale != resolution)
        Apply(&Config::ResolutionScale);
    if (Config::Fullscreen != fullscreen)
        Apply(&Config::Fullscreen);
    if (Config::AspectRatio != aspect)
        Apply(&Config::AspectRatio);
}

void SettingsHost::ApplyOnMainThread()
{
    if (g_windowPending.exchange(false))
        GameWindow::SetFullscreen(Config::Fullscreen);
    if (g_savePending.exchange(false))
        Config::Save();
}
