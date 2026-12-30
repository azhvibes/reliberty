// Switches for reproducible tests (dev builds).
//
// RELIBERTY_NO_TRAFFIC: no moving cars or pedestrians, so a recorded drive replays the same way
// every time (issue #7: a single car where the recording had none ruined the replay). Parked
// cars stay (they come from fixed spawn points, and a drive needs a car to start with);
// `NO_TRAFFIC=all` removes them too. Forces the multipliers that the script commands
// SET_RANDOM_CAR_DENSITY_MULTIPLIER (0x82A2FC30), SET_PED_DENSITY_MULTIPLIER (0x82A30E74) and,
// with `all`, SET_PARKED_CAR_DENSITY_MULTIPLIER (0x82A2FC34) write to zero every frame; cars and
// people already spawned stay until the game removes them. Live: the file `no_traffic` in the
// debug directory (containing `all` for parked cars too).

#include <stdafx.h>
#include "gta4_test_switches.h"
#include <kernel/memory.h>
#include <os/logger.h>
#include <fstream>

void TestSwitches::PerFrame()
{
    if (!Debug::kEnabled)
        return;
    static const char* s_value = Debug::Get("NO_TRAFFIC");
    static const bool s_noTraffic = s_value != nullptr;
    static bool s_parked = s_value != nullptr && strstr(s_value, "all") != nullptr;
    static uint32_t s_frame = 0;
    static bool s_live = false;
    if ((++s_frame % 30) == 0 && !s_noTraffic)
    {
        std::error_code ec;
        const auto path = Debug::Live("no_traffic");
        const bool live = std::filesystem::exists(path, ec);
        std::string text;
        if (live)
            std::getline(std::ifstream(path), text);
        const bool parked = text.find("all") != std::string::npos;
        if (live != s_live || (live && parked != s_parked))
            LOGF_IMPL(Utility, "Test", "no traffic: {}{}", live ? "on" : "off", live && parked ? " (parked cars too)" : "");
        s_live = live;
        if (live)
            s_parked = parked;
    }
    if (!s_noTraffic && !s_live)
        return;
    for (const uint32_t address : { GuestAddress(0x82A2FC30), GuestAddress(0x82A30E74) })
        *reinterpret_cast<be<float>*>(g_memory.base + address) = 0.0f;
    if (s_parked)
        *reinterpret_cast<be<float>*>(g_memory.base + GuestAddress(0x82A2FC34)) = 0.0f;
}
