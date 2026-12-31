#pragma once

#include <cstdint>
#include <string>

template<typename T, bool isHidden> class ConfigDef;

// Keyboard and mouse controls (issue #6), see gta4_controls.cpp.
namespace GTA4Controls
{
    bool IsPauseMenuActive();

    // Radians per mouse count for Config::MouseSensitivity (0..10, 5 = 0.002, x2 every 2.5 steps).
    float MouseRadiansPerCount();

    // Sets a [KeyboardMouse] Key_* binding (the settings menu, any thread); the game uses it from
    // its next input update.
    void SetBinding(ConfigDef<std::string, false>* binding, const std::string& value);

    // The player drives a vehicle.
    bool IsPlayerDriving();

    // The action whose key stands for a button of the scripts' pad (PAD_BUTTON number, 4..19): the one
    // the pad's standard layout gives that button in the pause menu, in a vehicle or on foot. Its key
    // is what the prompts show and what presses the button for the mission scripts.
    uint32_t ScriptButtonAction(uint32_t button, bool menu, bool driving);

    // The first key or button bound to an action (its INPUT_* index), or empty. Any thread.
    std::string FirstInput(uint32_t action);

    // A key bound to some action (any thread): what tells playing on the keyboard from Alt+Tab or
    // the volume keys.
    bool IsBoundKey(int scancode);

    // Pad buttons the keyboard holds down (XamInputGetState adds them): the phone keys press the
    // d-pad, since the phone only comes out for the pad's own d-pad up (raising the PHONE_TAKE_OUT
    // and FRONTEND_UP actions alone does not show it).
    uint16_t PadButtons();
}
