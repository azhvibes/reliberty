#pragma once

// Debugging tools: switches, traces, captures and live A/B triggers used to investigate the
// emulation. Compiled in by the dev presets (RELIBERTY_DEBUG_TOOLS); in release builds every
// accessor below is a constant, so the code behind it is removed by the compiler.
//
// Switches (Debug::Get): set RELIBERTY_<NAME> in the environment, or <NAME> in the [Debug]
// table of config.toml (the environment wins). Example: RELIBERTY_XENOS_FRAME_SUMMARY=1, or
//   [Debug]
//   XENOS_FRAME_SUMMARY = true
//
// Live files (Debug::Live): triggers and outputs while the game runs, in the debug directory:
// $RELIBERTY_LIVE_DIR, else <user dir>/debug, i.e. ~/.local/share/reliberty/debug (created when
// first used), e.g. `touch ~/.local/share/reliberty/debug/screenshot` writes screenshot.ppm there.
// See docs/debugging.md for the full list.

#include <cstdio>
#include <filesystem>

namespace Debug
{
#ifdef RELIBERTY_DEBUG_TOOLS
    inline constexpr bool kEnabled = true;

    // The value of switch <name>, or nullptr when it is not set (or set to false in the config).
    const char* Get(const char* name);

    // Path of live file <name> in the runtime directory (created on first use).
    std::filesystem::path Live(const char* name);
    const std::filesystem::path& LiveDirectory();

    // For triggers looked at while the game runs, often in every frame: whether live file <name> is
    // there, and the file opened for reading (nullptr if not). A thread of their own lists the
    // directory every 50 ms, so without the file the caller never touches the disk, which can hold
    // it up for 0.2 s (docs/engine-notes.md, "A freeze every 30 seconds").
    bool LiveExists(const char* name);
    FILE* OpenLive(const char* name);
#else
    inline constexpr bool kEnabled = false;
    inline constexpr const char* Get(const char*) { return nullptr; }
    inline std::filesystem::path Live(const char*) { return {}; }
    inline const std::filesystem::path& LiveDirectory() { static const std::filesystem::path empty; return empty; }
    inline constexpr bool LiveExists(const char*) { return false; }
    inline constexpr FILE* OpenLive(const char*) { return nullptr; }
#endif
}
