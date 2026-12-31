#pragma once

#include "menu_kit.h"

// The small pictures in PC settings that show what an option does. Drawn from shapes, no images.
namespace SettingsPictures
{
    enum class Picture { None, Resolution, Aspect, Scaling, AntiAliasing, Anisotropic, Shadow };

    // option: the index of the chosen one, in the order the menu lists them.
    void Draw(const MenuKit::Canvas& canvas, const MenuKit::Rect& rect, Picture picture, int option, ImU32 accent);
}
