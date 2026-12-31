#include "hid.h"
#include <ui/game_window.h>
#include <user/config.h>
#include <chrono>
#include <mutex>

hid::EInputDevice hid::g_inputDevice;
hid::EInputDevice hid::g_inputDeviceController;
hid::EInputDeviceExplicit hid::g_inputDeviceExplicit;

uint16_t hid::g_prohibitedButtons;
bool hid::g_isLeftStickProhibited;
bool hid::g_isRightStickProhibited;

void hid::SetProhibitedInputs(uint16_t wButtons, bool leftStick, bool rightStick)
{
    hid::g_prohibitedButtons = wButtons;
    hid::g_isLeftStickProhibited = leftStick;
    hid::g_isRightStickProhibited = rightStick;
}

bool hid::IsInputAllowed()
{
    return GameWindow::s_isFocused || Config::AllowBackgroundInput;
}

bool hid::IsInputDeviceController()
{
    return hid::g_inputDevice != hid::EInputDevice::Keyboard &&
        hid::g_inputDevice != hid::EInputDevice::Mouse;
}

namespace
{
    // Turn in radians since the last take. Deltas that nothing takes for 250 ms are dropped
    // rather than applied all at once later.
    class DeltaAccumulator
    {
        std::mutex m_mutex;
        float m_yaw = 0.0f;
        float m_pitch = 0.0f;
        std::chrono::steady_clock::time_point m_lastTake;

    public:
        void Add(float yaw, float pitch)
        {
            std::lock_guard lock(m_mutex);
            if (std::chrono::steady_clock::now() - m_lastTake > std::chrono::milliseconds(250))
            {
                m_yaw = 0.0f;
                m_pitch = 0.0f;
                return;
            }
            m_yaw += yaw;
            m_pitch += pitch;
        }

        bool Take(float& yaw, float& pitch)
        {
            std::lock_guard lock(m_mutex);
            m_lastTake = std::chrono::steady_clock::now();
            yaw = m_yaw;
            pitch = m_pitch;
            m_yaw = 0.0f;
            m_pitch = 0.0f;
            return yaw != 0.0f || pitch != 0.0f;
        }
    };

    DeltaAccumulator g_look;
    DeltaAccumulator g_scriptLook;
    DeltaAccumulator g_gyro;
}

void hid::AddLookDelta(float yaw, float pitch)
{
    g_look.Add(yaw, pitch);
    g_scriptLook.Add(yaw, pitch);
}

bool hid::TakeLookDelta(float& yaw, float& pitch)
{
    return g_look.Take(yaw, pitch);
}

bool hid::TakeScriptLookDelta(float& yaw, float& pitch)
{
    const bool moved = g_scriptLook.Take(yaw, pitch);
    return moved && IsKeyboardInUse();
}

void hid::AddGyroDelta(float yaw, float pitch)
{
    g_gyro.Add(yaw, pitch);
}

bool hid::TakeGyroDelta(float& yaw, float& pitch)
{
    return g_gyro.Take(yaw, pitch);
}
