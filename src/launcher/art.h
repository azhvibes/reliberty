#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

// The picture beside a game in the launcher: one of the paintings the game shows while it loads, read
// from the player's own game files. Nothing of it is part of reliberty.
namespace Art
{
    struct Picture
    {
        int width = 0, height = 0; // 16:9
        std::vector<uint8_t> pixels; // RGBA
    };

    // key: PlayedGame::key ("gta4-us", "tlad-us", "tbogt-us"). height: of the picture, in pixels. Takes
    // a moment; for a thread of its own. Nothing when the files are missing or not as expected.
    std::optional<Picture> Load(const std::filesystem::path& gameFiles, const std::string& key, int height);
}
