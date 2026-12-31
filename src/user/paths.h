#pragma once

#include <game_info.h>

#define USER_DIRECTORY "reliberty"

extern std::filesystem::path g_executableRoot;
inline std::unordered_map<std::string, std::filesystem::path> g_pathCache;

// portable.txt next to the executable: configuration and saves are kept next to it as well.
bool CheckPortable();

// Configuration: $XDG_CONFIG_HOME/reliberty (~/.config/reliberty).
const std::filesystem::path& GetConfigPath();

// Saves and other user data: $XDG_DATA_HOME/reliberty (~/.local/share/reliberty).
const std::filesystem::path& GetUserPath();

// A game copy (the Xbox 360 disc contents: default.xex, *.rpf, common/, xbox360/). The first of these
// with a default.xex: `chosen` (--gamefiles <dir>), $RELIBERTY_GAMEFILES, then next to the executable
// and in $XDG_DATA_HOME/reliberty: gamefiles-<id> and gamefiles. A plain gamefiles (what installs had
// before there was more than one game) counts only when it holds exactly this game.
struct GameFilesSearch
{
    std::filesystem::path found;    // empty if there is none, or if a folder named by the player holds another game
    std::vector<std::string> notes; // folders passed over because of what is in them, and why
};
GameFilesSearch FindGameFiles(std::string_view id, uint32_t mediaId, uint32_t imageSize, const std::filesystem::path& chosen = {});
std::vector<std::filesystem::path> GameFilesFolders(std::string_view id, const std::filesystem::path& chosen = {});

// The files of the game this executable is (user/game_files.cpp).
void SetGameFilesOverride(const std::filesystem::path& path);
const std::filesystem::path& GetGameFilesPath();
std::vector<std::filesystem::path> GetGameFilesSearchPaths();
const std::vector<std::string>& GetGameFilesNotes();

inline std::filesystem::path GetSavePath(bool = false)
{
    return GetUserPath() / g_game.saveFolder;
}

inline std::filesystem::path GetSaveFilePath(bool = false)
{
    return GetSavePath() / "GTA4SaveData.bin";
}

static std::string toLower(std::string str) {
    std::transform(str.begin(), str.end(), str.begin(), [](unsigned char c) { return std::tolower(c); });
    return str;
};

inline void BuildPathCache(const std::string& gamePath) {
    for (const auto& entry : std::filesystem::recursive_directory_iterator(gamePath)) {
        std::string fullPath = entry.path().string();
        std::string key = toLower(fullPath);
        g_pathCache[key] = entry.path();
    }
}

inline std::filesystem::path FindInPathCache(const std::string& targetPath) {
    std::string key = toLower(targetPath);
    auto it = g_pathCache.find(key);
    if (it != g_pathCache.end()) {
        return it->second;
    }
    return {};
}
