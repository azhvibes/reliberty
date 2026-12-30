#pragma once

// Changes to files inside the game's RPF archives, applied while the game reads them (nothing is
// written to the player's game files).
//
// A changed file is written over its old data when it fits in the old slot, or else appended past
// the end of the real archive (the game reads all of common.rpf into memory, so growth costs
// memory); its entry in the re-encrypted table of contents is updated, and reads of those ranges
// are served from memory. Used for common.rpf, and for the episodes' DLC1/DLC.rpf and DLC2/DLC.rpf of
// Episodes from Liberty City, which bring their own pause menu and texts under common/:
//   data/frontend_menus.xml  an "Exit to <platform>" option in the Game menu
//                            and Pause > Game > PC settings (user/game_menu_settings.h)
//   text/*.gxt               their labels (RL_EXIT, RL_GFX)

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace RpfOverlay
{
    // "Exit to <platform>" jumps from the Game screen (SCR_GAME) to a multiplayer screen single
    // player never shows; the host exits on that switch.
    // settings: the Pause > Game > PC settings screen (see user/game_menu_settings.h);
    // -1 when it could not be added.
    struct MenuScreens { int32_t game; int32_t exit; int32_t settings; };

    struct Overlay
    {
        uint64_t originalSize = 0;
        // Byte ranges served instead of the file: the re-encrypted table of contents, changed files
        // that still fit in their slot (entries are 2 KB aligned), and the others after the end.
        std::vector<std::pair<uint64_t, std::vector<uint8_t>>> regions;
        // The patched pause menu's screens and where it is in the archive.
        std::optional<MenuScreens> menu;
        uint64_t menuBegin = 0, menuEnd = 0;

        uint64_t Size() const
        {
            uint64_t size = originalSize;
            for (const auto& [offset, data] : regions)
                size = std::max<uint64_t>(size, offset + data.size());
            return size;
        }
    };

    // The overlay for an archive, or nullptr when it has none (built on first use).
    const Overlay* Get(const std::filesystem::path& archive);

    // Applies the overlay to a read of `length` bytes at `offset` whose first `bytesRead` bytes came
    // from the real file. Returns the number of valid bytes in `buffer`.
    uint32_t ApplyToRead(const Overlay& overlay, uint64_t offset, uint8_t* buffer, uint32_t length, uint32_t bytesRead);

    // The screens of the pause menu the game read last (each episode numbers them differently).
    std::optional<MenuScreens> MenuExitScreens();

    // "Linux", "Darwin", "FreeBSD", "Windows", ...
    const char* PlatformName();
}
