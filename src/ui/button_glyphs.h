#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Pictures of controller buttons, keys and mouse buttons for the game's button prompts
// (patches/gta4_button_prompts.cpp), drawn from shapes and the menus' bold font in the look of the
// game's own Xbox 360 ones. Nothing here is a file: no artwork is shipped.
namespace ButtonGlyphs
{
    struct Image
    {
        uint32_t width = 0, height = 0;
        std::vector<uint8_t> rgba; // straight alpha, width * height * 4
    };

    // One or more pictures side by side, one per line of `spec`:
    //   key:<label>     a key; Up, Down, Left and Right are drawn as arrows. Several labels
    //                   separated by tabs share one wide key (W A S D)
    //   mouse:<what>    left, right, middle, 4, 5 (buttons), up, down (wheel), or the movement:
    //                   any of the letters U D L R
    //   face:<what>     cross, circle, square, triangle
    //   shoulder:<text> trigger:<text> pill:<text> stick:<text>
    //   dpad:<what>     a d-pad with the arms U D L R lit ("" for none)
    // `height` is the height in pixels; every picture is at least as wide as high.
    Image Draw(const std::string& spec, uint32_t height);
}
