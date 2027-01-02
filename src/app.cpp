#include "app.h"
#include <gpu/video.h>
#include <kernel/function.h>
#include <kernel/memory.h>
#include <os/process.h>
#include <os/logger.h>
#include <os/file_writer.h>
#include <patches/patches.h>
#include <ui/game_window.h>
#include <user/config.h>
#include <user/paths.h>
#include <user/registry.h>

// =============================================================================
// GTA IV Application Layer
// =============================================================================
// This file contains the main application hooks for GTA IV recompilation.
// Function addresses (sub_XXXXXXXX) need to be identified through reverse
// engineering of the GTA IV Xbox 360 executable.
// =============================================================================

static std::thread::id g_mainThreadId = std::this_thread::get_id();

void App::Restart(std::vector<std::string> restartArgs)
{
    os::process::StartProcess(os::process::GetExecutablePath(), restartArgs, os::process::GetWorkingDirectory());
    Exit();
}

void App::RequestExit()
{
    static std::atomic<bool> s_requested{ false };
    if (s_requested.exchange(true))
        return;

    std::thread([]
    {
        extern std::atomic<int> g_openWriteHandles; // kernel/imports.cpp
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        if (g_openWriteHandles > 0)
            LOGF_UTILITY("Exit: waiting for {} file(s) being written", g_openWriteHandles.load());
        while (g_openWriteHandles > 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (g_openWriteHandles > 0)
            LOGF_UTILITY("Exit: {} file(s) still open for writing, exiting anyway", g_openWriteHandles.load());
        LOGN("Exiting");
        App::Exit();
    }).detach();
}

void App::Exit()
{
    Config::Save();
    LOGN("Ended normally"); // the last line of a log that has it: anything else was a crash or a kill

#ifdef _WIN32
    timeEndPeriod(1);
#endif

    os::file_writer::Flush();
    std::_Exit(0);
}

// =============================================================================
// GTA IV Function Hooks
// =============================================================================
// These hooks intercept recompiled PPC functions to add PC-specific behavior.
// The function addresses below are placeholders - they need to be identified
// by analyzing the GTA IV XEX executable.
//
// Key functions to identify:
// - CGame::CGame (game constructor/initialization)
// - CGame::Update (main game loop update)
// - CTimer::Update (frame timing)
// - grcDevice::Present (frame presentation)
// =============================================================================

// Placeholder: GTA IV main game initialization
// TODO: Find actual address by searching for initialization patterns
// PPC_FUNC_IMPL(__imp__sub_XXXXXXXX);
// PPC_FUNC(sub_XXXXXXXX)
// {
//     App::s_isInit = true;
//     App::s_language = Config::Language;
//     
//     // Set resolution
//     // ...
//     
//     __imp__sub_XXXXXXXX(ctx, base);
//     
//     InitPatches();
// }

// =============================================================================
// Frame Update Hook
// =============================================================================
// This hook is called every frame to update timing and handle window events.
// For now, we'll use a simple frame callback approach.

namespace GTA4FrameHooks
{
    static double s_lastFrameTime = 0.0;
    
    void OnFrameStart()
    {
        // Pump SDL events to prevent window from becoming unresponsive
        if (std::this_thread::get_id() == g_mainThreadId)
        {
            SDL_PumpEvents();
            SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
            GameWindow::Update();
        }
    }
    
    void OnFrameEnd(double deltaTime)
    {
        App::s_deltaTime = deltaTime;
        App::s_time += deltaTime;
        
        // Wait for vsync/frame pacing
        Video::WaitOnSwapChain();
    }
}

// =============================================================================
// Debug Logging Hooks
// =============================================================================

#if _DEBUG
// Generic file loading debug hook
// TODO: Hook into RAGE's file loading system for debugging
void LogFileLoad(const char* filePath)
{
    if (filePath && filePath[0] != '\0')
    {
        LOGFN_UTILITY("Loading file: {}", filePath);
    }
}
#endif

