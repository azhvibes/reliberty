#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// A game as the player sees it: Grand Theft Auto IV, or one of the two episodes, which share an
// executable (reliberty-eflc-<region>) but have entries of their own in the launcher, their own
// colours in the menus and their own settings.
struct PlayedGame
{
    std::string key;    // "gta4-us", "tlad-us", "tbogt-us"; empty for the episodes before one is chosen
    std::string region; // "US"
    const char* title = "";
    uint32_t accent = 0xF0A000; // 0xRRGGBB
    bool rainbow = false;       // The Ballad of Gay Tony: rules in its logo's colours
    int episode = 0;            // --episode: 1 The Lost and Damned, 2 The Ballad of Gay Tony, else 0

    // id: as in reliberty-<id> ("eflc-us").
    static PlayedGame Of(std::string_view id, int episode);
};
