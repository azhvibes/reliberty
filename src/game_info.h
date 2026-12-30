#pragma once

#include <cstdint>

// What the shared engine (libreliberty) needs to know about the game it is linked with. Each
// game's library defines it (hooks/game_info.cpp).
struct GameInfo
{
    const char* id;    // "gta4-us": as in reliberty-<id> and gamefiles-<id>
    const char* title;

    // default.xex's header (kernel/xex_identity.h).
    uint32_t mediaId;
    uint32_t imageSize;

    // Guest code, and where the table of its host functions is in guest memory (PPC_LOOKUP_FUNC).
    uint32_t codeBase;
    uint32_t codeSize;
    uint64_t functionTable;

    // Guest addresses the shared code uses itself.
    uint32_t currentMenuScreen;   // the pause menu's current screen: an index into frontend_menus.xml's <sMenuScreen> list
    uint32_t physicalAllocReturn; // in the XDK's physical allocation wrapper, after its call of the allocator
    uint32_t gpuPollWaitReturn;   // in the GPU poll thread, after its 30 ms wait

    // In the user folder. Per game rather than per region; GTA IV's are from before there were others.
    const char* saveFolder;
    const char* profileSettings;

    // Episodes from Liberty City: each DLC.rpf has a pause menu and texts of its own.
    bool episodeArchives;
};

extern const GameInfo g_game;
