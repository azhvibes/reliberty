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

// The player's game copy (the Xbox 360 disc contents: default.xex, *.rpf, common/, xbox360/).
// The first of these with a default.xex: --gamefiles <dir>, $RELIBERTY_GAMEFILES, then next to the
// executable and in $XDG_DATA_HOME/reliberty: gamefiles-<id> and gamefiles. A plain gamefiles (what
// installs had before there was more than one game) counts only when it holds exactly this game.
// Empty if none is found, or if --gamefiles or $RELIBERTY_GAMEFILES names another game's files.
void SetGameFilesOverride(const std::filesystem::path& path);
const std::filesystem::path& GetGameFilesPath();
std::vector<std::filesystem::path> GetGameFilesSearchPaths();
// Folders the search passed over because of what is in them, and why: one line each.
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
