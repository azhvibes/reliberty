// The files of the game this executable is (user/paths.h).

#include "paths.h"

namespace
{
    std::filesystem::path g_override;

    const GameFilesSearch& Search()
    {
        static const GameFilesSearch search = FindGameFiles(g_game.id, g_game.mediaId, g_game.imageSize, g_override);
        return search;
    }
}

void SetGameFilesOverride(const std::filesystem::path& path)
{
    g_override = path;
}

std::vector<std::filesystem::path> GetGameFilesSearchPaths()
{
    return GameFilesFolders(g_game.id, g_override);
}

const std::filesystem::path& GetGameFilesPath()
{
    return Search().found;
}

const std::vector<std::string>& GetGameFilesNotes()
{
    return Search().notes;
}
