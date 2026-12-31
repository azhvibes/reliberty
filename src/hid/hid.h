#pragma once

namespace hid
{
    enum class EInputDevice
    {
        Unknown,
        Keyboard,
        Mouse,
        Xbox,
        PlayStation
    };

    enum class EInputDeviceExplicit
    {
        Unknown,
        Xbox360,
        XboxOne,
        DualShock3,
        DualShock4,
        SwitchPro,
        Virtual,
        DualSense,
        Luna,
        Stadia,
        NvShield,
        SwitchJCLeft,
        SwitchJCRight,
        SwitchJCPair
    };

    // Whose buttons the game's texts show (patches/gta4_button_prompts.cpp).
    enum class EPromptDevice
    {
        Xbox,
        PlayStation3,
        PlayStation4,
        PlayStation5,
        Keyboard
    };

    // [Input] ButtonPrompts, or the device used last: a key bound in the game switches to the
    // keyboard, a pad button or stick back to the pad. The mouse and the gyro switch nothing: they
    // are used together with a pad (gyro as mouse). Without a pad it is the keyboard. Any thread.
    EPromptDevice GetPromptDevice();
    // The keyboard is the device used last, or the only one, whatever ButtonPrompts says. Any thread.
    bool IsKeyboardInUse();
    // The same for the pad alone, whether or not the keyboard was used last.
    bool PadHasPlayStationButtons();

    extern EInputDevice g_inputDevice;
    extern EInputDevice g_inputDeviceController;
    extern EInputDeviceExplicit g_inputDeviceExplicit;

    extern uint16_t g_prohibitedButtons;
    extern bool g_isLeftStickProhibited;
    extern bool g_isRightStickProhibited;

    void Init();

    uint32_t GetState(uint32_t dwUserIndex, XAMINPUT_STATE* pState);
    uint32_t SetState(uint32_t dwUserIndex, XAMINPUT_VIBRATION* pVibration);
    uint32_t GetCapabilities(uint32_t dwUserIndex, XAMINPUT_CAPABILITIES* pCaps);

    void SetProhibitedInputs(uint16_t wButtons = 0, bool leftStick = false, bool rightStick = false);
    bool IsInputAllowed();
    bool IsInputDeviceController();

    // 1:1 camera look (mouse, gyro; issue #26), in radians: positive yaw turns right, positive
    // pitch looks up. The camera hooks (patches/gta4_camera_look.cpp) take the sum once per
    // camera update and add it to the camera's heading and pitch, after the game's own stick
    // input. Deltas that no camera takes (menus, cutscenes) are dropped instead of piling up.
    void AddLookDelta(float yaw, float pitch);
    bool TakeLookDelta(float& yaw, float& pitch);

    // The same movement for the mission scripts' right stick (patches/gta4_controls.cpp), whether or
    // not a camera takes it: nothing while a pad is the device in use, as the mouse may be its gyro.
    bool TakeScriptLookDelta(float& yaw, float& pitch);

    // Native gyro aim (hid/gyro.cpp), in the same units; only the aiming cameras take it, so it
    // turns nothing else.
    void AddGyroDelta(float yaw, float pitch);
    bool TakeGyroDelta(float& yaw, float& pitch);

    // Mouse wheel notches (positive: up) for the wheel bindings (patches/gta4_controls.cpp).
    void AddWheel(int notches);

    // Main thread: captures the mouse for mouse look while the window has focus in gameplay outside
    // the pause menu, and releases it otherwise.
    void UpdateMouseCapture();
}
