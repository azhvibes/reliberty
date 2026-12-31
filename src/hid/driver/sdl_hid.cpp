#include <stdafx.h>
#include <SDL3/SDL.h>
#include <user/config.h>
#include <hid/hid.h>
#include <os/logger.h>
#include <ui/imgui_menu.h>
#include <ui/game_window.h>
#include <kernel/xdm.h>
#include <app.h>
#include <patches/gta4_controls.h>
#include <hid/gyro.h>
#include <kernel/memory.h>
#include <debugging/debug_options.h>
#include <thread>

#define TRANSLATE_INPUT(S, X) SDL_GetGamepadButton(controller, S) << FirstBitLow(X)
#define VIBRATION_TIMEOUT_MS 5000

class Controller
{
public:
    SDL_Gamepad* controller{};
    SDL_JoystickID id{ 0 };
    XAMINPUT_GAMEPAD state{};
    XAMINPUT_VIBRATION vibration{ 0, 0 };

    Controller() = default;

    // SDL3 opens gamepads by joystick instance ID (the "which" of SDL_EVENT_GAMEPAD_ADDED).
    explicit Controller(SDL_JoystickID instanceId) : controller(SDL_OpenGamepad(instanceId))
    {
        if (controller)
            id = instanceId;
    }

    SDL_GamepadType GetControllerType() const
    {
        return SDL_GetGamepadType(controller);
    }

    hid::EInputDevice GetInputDevice() const
    {
        switch (GetControllerType())
        {
            case SDL_GAMEPAD_TYPE_PS3:
            case SDL_GAMEPAD_TYPE_PS4:
            case SDL_GAMEPAD_TYPE_PS5:
                return hid::EInputDevice::PlayStation;
            case SDL_GAMEPAD_TYPE_XBOX360:
            case SDL_GAMEPAD_TYPE_XBOXONE:
                return hid::EInputDevice::Xbox;
            default:
                return hid::EInputDevice::Unknown;
        }
    }

    const char* GetControllerName() const
    {
        auto result = SDL_GetGamepadName(controller);

        if (!result)
            return "Unknown Device";

        return result;
    }

    void Close()
    {
        if (!controller)
            return;

        SDL_CloseGamepad(controller);

        controller = nullptr;
        id = 0;
    }

    bool CanPoll()
    {
        return controller;
    }

    void PollAxis()
    {
        if (!CanPoll())
            return;

        auto& pad = state;

        pad.sThumbLX = SDL_GetGamepadAxis(controller, SDL_GAMEPAD_AXIS_LEFTX);
        pad.sThumbLY = ~SDL_GetGamepadAxis(controller, SDL_GAMEPAD_AXIS_LEFTY);

        pad.sThumbRX = SDL_GetGamepadAxis(controller, SDL_GAMEPAD_AXIS_RIGHTX);
        pad.sThumbRY = ~SDL_GetGamepadAxis(controller, SDL_GAMEPAD_AXIS_RIGHTY);

        pad.bLeftTrigger = SDL_GetGamepadAxis(controller, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7;
        pad.bRightTrigger = SDL_GetGamepadAxis(controller, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7;
    }

    void Poll()
    {
        if (!CanPoll())
            return;

        auto& pad = state;

        pad.wButtons = 0;

        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_DPAD_UP, XAMINPUT_GAMEPAD_DPAD_UP);
        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_DPAD_DOWN, XAMINPUT_GAMEPAD_DPAD_DOWN);
        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_DPAD_LEFT, XAMINPUT_GAMEPAD_DPAD_LEFT);
        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_DPAD_RIGHT, XAMINPUT_GAMEPAD_DPAD_RIGHT);

        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_START, XAMINPUT_GAMEPAD_START);
        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_BACK, XAMINPUT_GAMEPAD_BACK);
        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_TOUCHPAD, XAMINPUT_GAMEPAD_BACK);

        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_LEFT_STICK, XAMINPUT_GAMEPAD_LEFT_THUMB);
        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_RIGHT_STICK, XAMINPUT_GAMEPAD_RIGHT_THUMB);

        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, XAMINPUT_GAMEPAD_LEFT_SHOULDER);
        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, XAMINPUT_GAMEPAD_RIGHT_SHOULDER);

        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_SOUTH, XAMINPUT_GAMEPAD_A);
        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_EAST, XAMINPUT_GAMEPAD_B);
        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_WEST, XAMINPUT_GAMEPAD_X);
        pad.wButtons |= TRANSLATE_INPUT(SDL_GAMEPAD_BUTTON_NORTH, XAMINPUT_GAMEPAD_Y);
    }

    void SetVibration(const XAMINPUT_VIBRATION& vibration)
    {
        if (!CanPoll())
            return;

        this->vibration = vibration;

        SDL_RumbleGamepad(controller, vibration.wLeftMotorSpeed * 256, vibration.wRightMotorSpeed * 256, VIBRATION_TIMEOUT_MS);
    }

    void SetLED(const uint8_t r, const uint8_t g, const uint8_t b) const
    {
        SDL_SetGamepadLED(controller, r, g, b);
    }
};

std::array<Controller, 4> g_controllers;
Controller* g_activeController;

// Gyro and accelerometer reports cost bandwidth (and battery), so they are on only while gyro aim
// is; set when a controller is added (see UpdateSensors).
static std::atomic<bool> g_sensorsDirty{ true };

inline Controller* EnsureController(uint32_t dwUserIndex)
{
    if (!g_controllers[dwUserIndex].controller)
        return nullptr;

    return &g_controllers[dwUserIndex];
}

inline size_t FindFreeController()
{
    for (size_t i = 0; i < g_controllers.size(); i++)
    {
        if (!g_controllers[i].controller)
            return i;
    }

    return -1;
}

inline Controller* FindController(int which)
{
    for (auto& controller : g_controllers)
    {
        if (controller.id == which)
            return &controller;
    }

    return nullptr;
}

static void SetControllerInputDevice(Controller* controller)
{
    if (g_activeController != controller)
        hid::gyro::Reset();

    g_activeController = controller;

    if (App::s_isLoading)
        return;

    hid::g_inputDevice = controller->GetInputDevice();
    hid::g_inputDeviceController = hid::g_inputDevice;

    auto controllerType = (hid::EInputDeviceExplicit)controller->GetControllerType();
    auto controllerName = controller->GetControllerName();

    // Only proceed if the controller type changes.
    if (hid::g_inputDeviceExplicit != controllerType)
    {
        hid::g_inputDeviceExplicit = controllerType;

        if (controllerType == hid::EInputDeviceExplicit::Unknown)
        {
            LOGFN("Detected controller: {} (Unknown Controller Type)", controllerName);
        }
        else
        {
            LOGFN("Detected controller: {}", controllerName);
        }
    }
}

// GetPromptDevice: the pad in use, or none (Keyboard), and whether a key was used after it.
static std::atomic<hid::EPromptDevice> g_padPrompts{ hid::EPromptDevice::Keyboard };
static std::atomic<bool> g_keyboardUsed{ false };

static hid::EPromptDevice PromptDeviceOf(const Controller& controller)
{
    switch (controller.GetControllerType())
    {
    case SDL_GAMEPAD_TYPE_PS3: return hid::EPromptDevice::PlayStation3;
    case SDL_GAMEPAD_TYPE_PS4: return hid::EPromptDevice::PlayStation4;
    case SDL_GAMEPAD_TYPE_PS5: return hid::EPromptDevice::PlayStation5;
    default: return hid::EPromptDevice::Xbox;
    }
}

hid::EPromptDevice hid::GetPromptDevice()
{
    const EPromptDevice pad = g_padPrompts.load(std::memory_order_relaxed);
    switch (Config::ButtonPrompts)
    {
    case EButtonPrompts::Xbox: return EPromptDevice::Xbox;
    case EButtonPrompts::PlayStation: return pad == EPromptDevice::PlayStation3 || pad == EPromptDevice::PlayStation4 ? pad : EPromptDevice::PlayStation5;
    case EButtonPrompts::Keyboard: return EPromptDevice::Keyboard;
    default: return g_keyboardUsed.load(std::memory_order_relaxed) ? EPromptDevice::Keyboard : pad;
    }
}

bool hid::IsKeyboardInUse()
{
    return g_keyboardUsed.load(std::memory_order_relaxed) || g_padPrompts.load(std::memory_order_relaxed) == EPromptDevice::Keyboard;
}

bool hid::PadHasPlayStationButtons()
{
    const EPromptDevice pad = g_padPrompts.load(std::memory_order_relaxed);
    return Config::ButtonPrompts == EButtonPrompts::PlayStation || (Config::ButtonPrompts != EButtonPrompts::Xbox &&
        (pad == EPromptDevice::PlayStation3 || pad == EPromptDevice::PlayStation4 || pad == EPromptDevice::PlayStation5));
}

static void SetControllerLED(Controller& controller)
{
    controller.SetLED(0, 37, 184);
}

bool HID_OnSDLEvent(void*, SDL_Event* event)
{
    switch (event->type)
    {
        case SDL_EVENT_GAMEPAD_ADDED:
        {
            const auto freeIndex = FindFreeController();

            if (freeIndex != -1)
            {
                auto controller = Controller(event->gdevice.which);

                g_controllers[freeIndex] = controller;

                SetControllerLED(controller);
                g_sensorsDirty = true;
            }

            break;
        }

        case SDL_EVENT_GAMEPAD_REMOVED:
        {
            auto* controller = FindController(event->gdevice.which);

            if (controller)
                controller->Close();

            break;
        }

        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
        {
            auto* controller = FindController(event->gdevice.which);

            if (!controller)
                break;

            if (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION)
            {
                if (abs(event->gaxis.value) > 8000)
                {
                    SDL_HideCursor();
                    SetControllerInputDevice(controller);
                    g_keyboardUsed = false;
                }

                controller->PollAxis();
            }
            else
            {
                SDL_HideCursor();
                SetControllerInputDevice(controller);
                if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
                    g_keyboardUsed = false;

                controller->Poll();
            }

            break;
        }

        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            hid::g_inputDevice = hid::EInputDevice::Keyboard;
            if (event->type == SDL_EVENT_KEY_DOWN && !event->key.repeat && GTA4Controls::IsBoundKey(event->key.scancode))
                g_keyboardUsed = true;
            break;

        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
        {
            // Mouse look (patches/gta4_controls.cpp): while captured, motion turns the camera 1:1.
            if (GameWindow::s_pWindow && SDL_GetWindowRelativeMouseMode(GameWindow::s_pWindow))
            {
                if (event->type == SDL_EVENT_MOUSE_MOTION)
                {
                    const float scale = GTA4Controls::MouseRadiansPerCount();
                    hid::AddLookDelta(event->motion.xrel * scale, (Config::InvertMouse ? 1.0f : -1.0f) * event->motion.yrel * scale);
                }

                hid::g_inputDevice = hid::EInputDevice::Mouse;
                break;
            }

            if (!GameWindow::IsFullscreen() || GameWindow::s_isFullscreenCursorVisible)
                SDL_ShowCursor();

            hid::g_inputDevice = hid::EInputDevice::Mouse;

            break;
        }

        case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
        {
            // Native gyro aim: the active controller's sensors only.
            if (!g_activeController || g_activeController->id != event->gsensor.which)
                break;

            if (event->gsensor.sensor == SDL_SENSOR_GYRO)
                hid::gyro::OnGyro(event->gsensor.data, event->gsensor.sensor_timestamp);
            else if (event->gsensor.sensor == SDL_SENSOR_ACCEL)
                hid::gyro::OnAccel(event->gsensor.data);

            break;
        }

        case SDL_EVENT_MOUSE_WHEEL:
            hid::AddWheel(event->wheel.integer_y * (event->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1));
            break;

        case SDL_EVENT_WINDOW_FOCUS_LOST:
        {
            // Stop vibrating controllers on focus lost.
            for (auto& controller : g_controllers)
                controller.SetVibration({ 0, 0 });

            break;
        }

    }

    return true;
}

// Testing aid (dev builds): PAD_SIM=<ps3|ps4|ps5|xbox>[,<s>...] connects a pad that does nothing but
// push its right stick a little (within the game's dead zone) at those seconds after the start.
static void StartPadSimulation()
{
    if constexpr (!Debug::kEnabled)
        return;
    const char* value = Debug::Get("PAD_SIM");
    if (value == nullptr)
        return;
    const std::string_view type(value, strcspn(value, ","));
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.vendor_id = type == "xbox" ? 0x045E : 0x054C;
    desc.product_id = type == "ps3" ? 0x0268 : type == "ps4" ? 0x09CC : type == "ps5" ? 0x0CE6 : 0x028E;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.name = "Simulated pad";
    const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    LOGF_UTILITY("Simulated pad: {} {}", type, id != 0 ? "connected" : SDL_GetError());
    std::vector<float> times;
    for (const char* at = strchr(value, ','); at != nullptr; at = strchr(at + 1, ','))
        times.push_back(float(atof(at + 1)));
    if (id == 0 || times.empty())
        return;
    std::thread([id, times, start = std::chrono::steady_clock::now()]
    {
        SDL_Joystick* joystick = SDL_OpenJoystick(id);
        for (const float time : times)
        {
            std::this_thread::sleep_until(start + std::chrono::milliseconds(int64_t(time * 1000.0f)));
            LOGF_UTILITY("Simulated pad: stick at {} s", time);
            SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHTX, 9000);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHTX, 0);
        }
    }).detach();
}

void hid::Init()
{
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_GAMECUBE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "1"); // PS4/PS5 rumble (was HIDAPI_PS4/PS5_RUMBLE)
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_PLAYER_LED, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_WII, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_STEAM, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_STEAMDECK, "1");
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "1");
    
    // SDL3 gamepad buttons are positional (SOUTH/EAST/WEST/NORTH), which is what the old
    // SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS=0 gave us (no A/B swap on Nintendo controllers).

    SDL_InitSubSystem(SDL_INIT_EVENTS);
    SDL_AddEventWatch(HID_OnSDLEvent, nullptr);

    SDL_InitSubSystem(SDL_INIT_GAMEPAD);

    hid::gyro::StartSimulation();
    StartPadSimulation();

    // Load controller mappings from SDL_GameControllerDB
    if (int mappings = SDL_AddGamepadMappingsFromFile("gamecontrollerdb.txt"); mappings > 0) {
        LOGFN("Loaded {} controller mapping(s) from SDL_GameControllerDB ({})", mappings, "gamecontrollerdb.txt");
    }
}

// The game polls the pad from its own threads, and in gameplay the main thread rarely reaches the
// kernel calls that pump SDL events, so the event-driven pad state would go stale. Update the
// controllers here (SDL_UpdateGamepads is safe off the video thread; any events it raises
// still reach HID_OnSDLEvent through the event watch) and read the pad directly.
static Controller* RefreshActiveController()
{
    static std::atomic<int64_t> s_lastUpdate{};
    const int64_t now = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t last = s_lastUpdate.load(std::memory_order_relaxed);
    if (now - last >= 2000 && s_lastUpdate.compare_exchange_strong(last, now))
        SDL_UpdateGamepads();

    if (!g_activeController || !g_activeController->CanPoll())
    {
        g_activeController = nullptr;
        for (auto& controller : g_controllers)
        {
            if (controller.CanPoll())
            {
                g_activeController = &controller;
                break;
            }
        }
    }

    if (g_activeController)
    {
        g_activeController->Poll();
        g_activeController->PollAxis();
    }
    g_padPrompts = g_activeController ? PromptDeviceOf(*g_activeController) : hid::EPromptDevice::Keyboard;

    return g_activeController;
}

uint32_t hid::GetState(uint32_t dwUserIndex, XAMINPUT_STATE* pState)
{
    static uint32_t packet;

    if (!pState)
        return ERROR_BAD_ARGUMENTS;

    memset(pState, 0, sizeof(*pState));

    pState->dwPacketNumber = packet++;

    if (!RefreshActiveController())
        return ERROR_DEVICE_NOT_CONNECTED;

    pState->Gamepad = g_activeController->state;

    return ERROR_SUCCESS;
}

uint32_t hid::SetState(uint32_t dwUserIndex, XAMINPUT_VIBRATION* pVibration)
{
    if (!pVibration)
        return ERROR_BAD_ARGUMENTS;

    if (!g_activeController)
        return ERROR_DEVICE_NOT_CONNECTED;

    g_activeController->SetVibration(*pVibration);

    return ERROR_SUCCESS;
}

uint32_t hid::GetCapabilities(uint32_t dwUserIndex, XAMINPUT_CAPABILITIES* pCaps)
{
    if (!pCaps)
        return ERROR_BAD_ARGUMENTS;

    // User 0's pad is always connected: without a controller it is the keyboard, which
    // XamInputGetState merges in, so the game does not wait for a controller (issue #19).
    Controller* controller = RefreshActiveController();

    memset(pCaps, 0, sizeof(*pCaps));

    pCaps->Type = XAMINPUT_DEVTYPE_GAMEPAD;
    pCaps->SubType = XAMINPUT_DEVSUBTYPE_GAMEPAD; // TODO: other types?
    pCaps->Flags = 0;

    if (controller)
    {
        pCaps->Gamepad = controller->state;
        pCaps->Vibration = controller->vibration;
    }

    return ERROR_SUCCESS;
}

extern std::atomic<bool> g_gameplayShown; // kernel/xam.cpp

static void UpdateSensors()
{
    static bool s_enabled = false;
    const bool enabled = Config::GyroAim;
    if (enabled == s_enabled && !g_sensorsDirty.exchange(false))
        return;
    s_enabled = enabled;

    for (auto& controller : g_controllers)
    {
        if (!controller.CanPoll())
            continue;
        for (const SDL_SensorType sensor : { SDL_SENSOR_GYRO, SDL_SENSOR_ACCEL })
            if (SDL_GamepadHasSensor(controller.controller, sensor))
                SDL_SetGamepadSensorEnabled(controller.controller, sensor, enabled);
    }
}

void hid::UpdateMouseCapture()
{
    UpdateSensors();

    if (!GameWindow::s_pWindow)
        return;

    const bool capture = Config::MouseLook && GameWindow::s_isFocused &&
        g_gameplayShown.load(std::memory_order_relaxed) && !GTA4Controls::IsPauseMenuActive() &&
        !ImGuiMenu::AnyOpen();
    if (SDL_GetWindowRelativeMouseMode(GameWindow::s_pWindow) != capture)
    {
        SDL_SetWindowRelativeMouseMode(GameWindow::s_pWindow, capture);
        LOGF_UTILITY("mouse {}", capture ? "captured" : "released");
    }
}
