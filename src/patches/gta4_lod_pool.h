// Layout of the LOD/link node pool's manager, which differs between the two games.
//
// GTA IV keeps the free node indices as a stack at +116: stack[used..capacity) are free. EFLC made
// it a ring with two more words behind it, +120 (the next index to hand out) and +124 (where a
// released one goes), so capacity - used indices from +120 on are free, wrapping at the capacity,
// and every later field moved up by 8. +38 (capacity), +42 (used) and +112 (nodes) are the same.
#pragma once

#include <cstdint>

namespace LodPool
{
#ifdef RELIBERTY_GAME_EFLC
    constexpr bool kFreeRing = true;
    constexpr uint32_t kSlots = 140; // 64-byte slots
#else
    constexpr bool kFreeRing = false;
    constexpr uint32_t kSlots = 132;
#endif
    constexpr uint32_t kCapacity = 38;
    constexpr uint32_t kUsed = 42;
    constexpr uint32_t kNodes = 112;
    constexpr uint32_t kFree = 116;
    constexpr uint32_t kFreeHead = 120; // EFLC only
    constexpr uint32_t kSize = kSlots + 4; // up to the last field used here
}
