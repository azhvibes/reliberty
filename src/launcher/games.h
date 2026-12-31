#pragma once

#include <user/played_game.h>
#include <filesystem>
#include <string>
#include <vector>

// The games installed beside the launcher: reliberty-gta4-<region> is one, reliberty-eflc-<region> two,
// The Lost and Damned and The Ballad of Gay Tony.
struct InstalledGame
{
    PlayedGame game;
    std::string id;                  // "eflc-us"
    std::filesystem::path executable;
    std::string title;               // with the region when the same game is there more than once
    bool showRegion = false;
};

std::vector<InstalledGame> FindInstalledGames(const std::filesystem::path& folder);

// The game's files, where the game itself will look for them; empty when they are not there.
std::filesystem::path FindFilesOf(const InstalledGame& game);

// Starts the game with the launcher's own options (argv[1]...). On Linux the game takes the launcher's
// place and this only returns when that fails. On Windows it returns once the game has started, and
// WaitForGame when it has ended, with its exit code: whoever started reliberty waits for the launcher.
bool StartGame(const InstalledGame& game, int argc, char** argv);
int WaitForGame();
