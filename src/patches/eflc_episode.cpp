// Episodes from Liberty City: which of the two episodes is played.
//
// --episode (App::s_episode) answers the game's own episode selection at startup, for the launcher's
// entries. The game then does what it does after a choice: it loads the newest save of that episode
// (its saves' names start with "TLaD" or "TBoGT"), or starts a new game when there is none.
// Loading a save of the other episode in the pause menu switches to that episode, and to its settings.

#include <stdafx.h>

#ifdef RELIBERTY_GAME_EFLC

#include <app.h>
#include <kernel/memory.h>
#include <os/logger.h>
#include <ui/settings_host.h>

// EFLC only, so these are its own addresses and not in addresses.txt.
static constexpr uint32_t kChosenEpisode = 0x82A93154; // 1: The Lost and Damned, 2: The Ballad of Gay Tony, -1: none yet

bool EFLC_SelectEpisode(PPCRegister& state)
{
    static bool s_done = false; // once: a selection the player gets back to is theirs
    if (s_done || App::s_episode == 0)
        return false;
    s_done = true;
    LOGF_UTILITY("episode {} selected (--episode)", App::s_episode);
    *static_cast<uint32_t*>(g_memory.Translate(kChosenEpisode)) = ByteSwap(uint32_t(App::s_episode));
    state.s64 = 4;
    return true;
}

void EFLC_EpisodeStarts(PPCRegister& episode)
{
    const int number = episode.s32 == 2 ? 2 : 1; // the game takes 0 for the first one
    LOGF_UTILITY("episode {} starts", number);
    SettingsHost::SetEpisode(number);
}

#endif
