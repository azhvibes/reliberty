#include "played_game.h"

#include <cctype>

PlayedGame PlayedGame::Of(std::string_view id, int episode)
{
    const size_t dash = id.rfind('-');
    const std::string suffix = dash == std::string_view::npos ? std::string() : std::string(id.substr(dash));

    PlayedGame game;
    for (size_t i = 1; i < suffix.size(); i++)
        game.region += char(std::toupper(static_cast<unsigned char>(suffix[i])));

    if (!id.starts_with("eflc"))
    {
        game.key = id;
        game.title = "Grand Theft Auto IV";
        return game;
    }
    game.episode = episode;
    switch (episode)
    {
    case 1:
        game.key = "tlad" + suffix;
        game.title = "The Lost and Damned";
        game.accent = 0xC2211A;
        break;
    case 2:
        game.key = "tbogt" + suffix;
        game.title = "The Ballad of Gay Tony";
        game.accent = 0xE0187A;
        game.rainbow = true;
        break;
    default:
        game.title = "Episodes from Liberty City";
        break;
    }
    return game;
}
