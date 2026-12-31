#include <stdafx.h>
#include <game_info.h>

#include "game_config.h"

constinit const GameInfo g_game = {
    .id = RELIBERTY_GAME_ID,
    .title = RELIBERTY_GAME_TITLE,
    .mediaId = RELIBERTY_GAME_MEDIA_ID,
    .imageSize = RELIBERTY_GAME_IMAGE_SIZE,
    .codeBase = uint32_t(PPC_CODE_BASE),
    .codeSize = uint32_t(PPC_CODE_SIZE),
    .functionTable = PPC_IMAGE_BASE + PPC_IMAGE_SIZE,
    .currentMenuScreen = GuestAddress(0x82BEC844),
    .physicalAllocReturn = GuestAddress(0x829A21AC),
    .gpuPollWaitReturn = GuestAddress(0x829DDD48),
#ifdef RELIBERTY_GAME_EFLC
    .saveFolder = "save-eflc",
    .profileSettings = "profile_settings-eflc.bin",
    .episodeArchives = true,
#else
    .saveFolder = "save",
    .profileSettings = "profile_settings.bin",
    .episodeArchives = false,
#endif
};
