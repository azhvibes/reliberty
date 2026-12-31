#pragma once

// PC settings (ui/settings_menu.h) in the game: what is being played, and how changes take effect.
namespace SettingsHost
{
    // After Config::Load. episode: Episodes from Liberty City, 0 when not chosen yet.
    void Init(int episode);
    // The episode that starts, for a new game or a save: its own settings take effect.
    void SetEpisode(int episode);

    // Called on the main thread (SDL pump): window changes and saving the configuration.
    void ApplyOnMainThread();
}
