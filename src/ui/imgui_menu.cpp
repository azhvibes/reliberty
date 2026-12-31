#include "imgui_menu.h"
#include "cheats_menu.h"
#include "game_window.h"
#include "menu_kit.h"
#include "settings_menu.h"
#include <gpu/video.h>
#include <hid/hid.h>
#include <user/config.h>
#include <roboto_medium.h>
#include <algorithm>
#include <atomic>
#include <chrono>

namespace
{
    std::atomic<int64_t> g_closedNs{ 0 };

    std::atomic<uint16_t> g_padButtons{ 0 };
    std::atomic<int16_t> g_padLeftX{ 0 }, g_padLeftY{ 0 };
    uint16_t g_buttons = 0, g_previousButtons = 0; // render thread (BeginFrame)

    // Roboto baked at two sizes; the nearer one is scaled to the text size.
    constexpr float kFontSizes[] = { 24.0f, 48.0f };
    ImFont* g_fonts[std::size(kFontSizes)] = {};

    constexpr ImVec4 kBlack(0.0f, 0.0f, 0.0f, 1.0f);
    constexpr ImVec4 kText(0.90f, 0.90f, 0.90f, 1.0f);
    constexpr ImVec4 kTextDim(0.55f, 0.55f, 0.55f, 1.0f);
    constexpr ImVec4 kFrame(0.12f, 0.12f, 0.12f, 1.0f);
    constexpr ImVec4 kLine(1.0f, 1.0f, 1.0f, 0.15f);

    ImGuiStyle g_savedStyle;

    int64_t NowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
}

void ImGuiMenu::AddFonts(ImFontAtlas* atlas)
{
    for (size_t i = 0; i < std::size(kFontSizes); i++)
    {
        ImFontConfig config;
        config.FontDataOwnedByAtlas = false;
        config.OversampleH = 2;
        snprintf(config.Name, sizeof(config.Name), "Roboto Medium %gpx", kFontSizes[i]);
        g_fonts[i] = atlas->AddFontFromMemoryTTF(const_cast<uint8_t*>(g_robotoMedium), int(sizeof(g_robotoMedium)), kFontSizes[i], &config);
    }
}

void ImGuiMenu::SetPad(uint16_t buttons, int16_t leftX, int16_t leftY)
{
    g_padButtons = buttons;
    g_padLeftX = leftX;
    g_padLeftY = leftY;
}

bool ImGuiMenu::AnyOpen()
{
    return CheatsMenu::IsOpen() || SettingsMenu::IsOpen();
}

bool ImGuiMenu::BlocksInput()
{
    return AnyOpen() || NowNs() - g_closedNs.load(std::memory_order_relaxed) < 400'000'000;
}

void ImGuiMenu::NoteClosed()
{
    g_closedNs = NowNs();
}

void ImGuiMenu::BeginFrame()
{
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags &= ~(ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad);
    if (!AnyOpen())
    {
        g_buttons = g_previousButtons = 0;
        io.MouseDrawCursor = false;
        return;
    }
    // The pad from XamInputGetState, not from the imgui backend (that one reads SDL itself only
    // with NavEnableGamepad set during its NewFrame, which it isn't).
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    g_previousButtons = g_buttons;
    g_buttons = g_padButtons.load();
    if (SettingsMenu::IsOpen())
    {
        MenuKit::SetPlayStationPad(hid::PadHasPlayStationButtons());
        MenuKit::SetPad(g_buttons, float(g_padLeftX.load()) / 32767.0f, float(g_padLeftY.load()) / 32767.0f);
        io.ConfigFlags &= ~(ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad);
    }
    else if (g_buttons != 0)
        MenuKit::SetUsingPad(true);
    const std::pair<ImGuiKey, uint16_t> keys[] = {
        { ImGuiKey_GamepadDpadUp, XAMINPUT_GAMEPAD_DPAD_UP }, { ImGuiKey_GamepadDpadDown, XAMINPUT_GAMEPAD_DPAD_DOWN },
        { ImGuiKey_GamepadDpadLeft, XAMINPUT_GAMEPAD_DPAD_LEFT }, { ImGuiKey_GamepadDpadRight, XAMINPUT_GAMEPAD_DPAD_RIGHT },
        { ImGuiKey_GamepadFaceDown, XAMINPUT_GAMEPAD_A }, { ImGuiKey_GamepadFaceRight, XAMINPUT_GAMEPAD_B },
        { ImGuiKey_GamepadFaceLeft, XAMINPUT_GAMEPAD_X }, { ImGuiKey_GamepadFaceUp, XAMINPUT_GAMEPAD_Y } };
    for (const auto& [key, button] : keys)
        io.AddKeyEvent(key, (g_buttons & button) != 0);
    const auto stick = [&](ImGuiKey key, float value)
    {
        const float v = std::clamp((value - 0.25f) / 0.75f, 0.0f, 1.0f);
        io.AddKeyAnalogEvent(key, v > 0.0f, v);
    };
    const float x = float(g_padLeftX.load()) / 32767.0f, y = float(g_padLeftY.load()) / 32767.0f;
    stick(ImGuiKey_GamepadLStickLeft, -x);
    stick(ImGuiKey_GamepadLStickRight, x);
    stick(ImGuiKey_GamepadLStickUp, y);
    stick(ImGuiKey_GamepadLStickDown, -y);

    // The mouse is free while open; in fullscreen the system cursor stays hidden unless shown.
    io.MouseDrawCursor = GameWindow::IsFullscreen() && !GameWindow::s_isFullscreenCursorVisible && !hid::IsInputDeviceController();
}

bool ImGuiMenu::PadPressed(uint16_t button)
{
    return (g_buttons & button) != 0 && (g_previousButtons & button) == 0;
}

bool ImGuiMenu::BackPressed()
{
    return PadPressed(XAMINPUT_GAMEPAD_B) && !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
}

float ImGuiMenu::TextSize()
{
    return std::max(16.0f, float(Video::s_viewportHeight) * 0.022f) * std::clamp(float(Config::MenuScale), 0.5f, 2.0f);
}

bool ImGuiMenu::PushStyle(bool opaque)
{
    const float textSize = TextSize();
    const size_t fontIndex = textSize > 32.0f ? 1 : 0;
    ImFont* font = g_fonts[fontIndex];
    if (font == nullptr)
        return false;
    const float unit = textSize / 13.0f; // imgui's sizes are made for its 13 px font

    g_savedStyle = ImGui::GetStyle();
    ImGuiStyle& style = ImGui::GetStyle();
    style = ImGuiStyle();
    ImGui::StyleColorsDark(&style);
    style.WindowRounding = 0.0f;
    style.FrameRounding = 0.0f;
    style.GrabRounding = 0.0f;
    style.TabRounding = 0.0f;
    style.ScrollbarRounding = 0.0f;
    style.PopupRounding = 0.0f;
    style.WindowPadding = ImVec2(12.0f, 10.0f);
    style.FramePadding = ImVec2(8.0f, 5.0f);
    style.ItemSpacing = ImVec2(8.0f, 6.0f);
    style.WindowTitleAlign = ImVec2(0.5f, 0.5f);
    style.ScaleAllSizes(unit);

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_Text] = kText;
    colors[ImGuiCol_TextDisabled] = kTextDim;
    colors[ImGuiCol_WindowBg] = ImVec4(0.0f, 0.0f, 0.0f, opaque ? 1.0f : 0.85f);
    colors[ImGuiCol_ChildBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_PopupBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.95f);
    colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.6f);
    colors[ImGuiCol_Border] = Gold(0.6f);
    colors[ImGuiCol_Separator] = kLine;
    colors[ImGuiCol_TitleBg] = kBlack;
    colors[ImGuiCol_TitleBgActive] = kBlack;
    colors[ImGuiCol_TitleBgCollapsed] = kBlack;
    for (ImGuiCol col : { ImGuiCol_FrameBg, ImGuiCol_Button, ImGuiCol_Header, ImGuiCol_Tab, ImGuiCol_TabDimmed })
        colors[col] = kFrame;
    for (ImGuiCol col : { ImGuiCol_FrameBgHovered, ImGuiCol_ButtonHovered, ImGuiCol_HeaderHovered, ImGuiCol_TabHovered })
        colors[col] = Gold(0.35f);
    for (ImGuiCol col : { ImGuiCol_FrameBgActive, ImGuiCol_ButtonActive, ImGuiCol_HeaderActive })
        colors[col] = Gold(0.6f);
    colors[ImGuiCol_TabSelected] = Gold(0.3f);
    colors[ImGuiCol_TabDimmedSelected] = Gold(0.3f);
    colors[ImGuiCol_TabSelectedOverline] = Gold();
    colors[ImGuiCol_TabDimmedSelectedOverline] = Gold();
    colors[ImGuiCol_CheckMark] = Gold();
    colors[ImGuiCol_SliderGrab] = Gold(0.8f);
    colors[ImGuiCol_SliderGrabActive] = Gold();
    colors[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_ScrollbarGrab] = kFrame;
    colors[ImGuiCol_ScrollbarGrabHovered] = Gold(0.5f);
    colors[ImGuiCol_ScrollbarGrabActive] = Gold();
    colors[ImGuiCol_TextSelectedBg] = Gold(0.35f);
    colors[ImGuiCol_NavHighlight] = Gold();
    colors[ImGuiCol_TableHeaderBg] = kFrame;
    colors[ImGuiCol_TableBorderLight] = kLine;
    colors[ImGuiCol_TableBorderStrong] = kLine;
    colors[ImGuiCol_TableRowBgAlt] = ImVec4(1.0f, 1.0f, 1.0f, 0.04f);

    // Every window drawn until PopStyle (popups included) gets the text size.
    ImGui::GetIO().FontGlobalScale = textSize / kFontSizes[fontIndex];
    ImGui::PushFont(font);
    return true;
}

void ImGuiMenu::PopStyle()
{
    ImGui::GetIO().FontGlobalScale = 1.0f;
    ImGui::PopFont();
    ImGui::GetStyle() = g_savedStyle;
}

void ImGuiMenu::Heading(const char* text)
{
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, Gold());
    ImGui::SeparatorText(text);
    ImGui::PopStyleColor();
}
