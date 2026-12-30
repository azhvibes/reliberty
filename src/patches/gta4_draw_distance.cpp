// Map objects as the IDE files define them, and guards in the lists of placed entities.
//
// The IDE loader (sub_825BF1C0, r3 = file path) parses each object line, stores its draw distance
// as a float at model info + 44 and calls sub_825B97D8 (r3 = model info) from each of the four
// section parsers. With RELIBERTY_STREAM_TRACE those calls are recorded, so traces can name a
// model by its IDE file and position in it (DrawDistance::ModelSource) and each file's distances
// are logged as parsed.
//
// Until issue #63 this file also scaled the draw distances of procobj.ide and /maps/props/
// (Pause > Game > PC settings > Draw distance, 1x / 2x; 4x and 8x until issue #21). Removed:
// raised distances made Niko fall through the map (8x), left removed buildings in the game's lists
// (the guards below, issue #21), hid buildings whose LOD group held a scaled prop, and made
// procedural weeds appear without their fade-in (issue #63). docs/engine-notes.md has the details.

#include <stdafx.h>
#include "gta4_draw_distance.h"
#include "gta4_lod_pool.h"
#include <cpu/ppc_context.h>
#include <kernel/memory.h>
#include <os/logger.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace
{
    bool Recording()
    {
        static const bool enabled = Debug::Get("STREAM_TRACE") != nullptr;
        return enabled;
    }

    struct Model
    {
        float distance;    // as parsed from the IDE file
        uint16_t file;     // index into g_files
        uint16_t ordinal;  // position in that file
    };

    std::mutex g_mutex;
    std::vector<std::string> g_files; // IDE paths, in load order
    std::unordered_map<uint32_t, Model> g_models; // model info -> where it was defined
    uint16_t g_fileModels = 0; // models of the file being loaded so far

    thread_local bool t_inLoader = false;

    uint16_t GuestU16(uint32_t address)
    {
        return ByteSwap(*reinterpret_cast<const uint16_t*>(g_memory.base + address));
    }

    uint32_t GuestU32(uint32_t address)
    {
        return ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.base + address));
    }

    bool GuestReadable(uint32_t address, uint32_t size)
    {
        return address >= 0x10000 && uint64_t(address) + size <= 0x100000000ull;
    }

    // Issue #21: a removed building (model -1) is skipped in the game lists but the main
    // walker's skip path does not unlink it, so the same entries are paid every walk. Track
    // them by address so a long run can show whether the dirty set grows or is re-skipped.
    std::mutex g_removedMutex;
    std::unordered_map<uint32_t, uint32_t> g_removedSkips;
    std::atomic<uint32_t> g_removedTotal{ 0 };
    std::atomic<uint32_t> g_removedUnlinked{ 0 };
}

extern "C" PPC_FUNC(__imp__sub_825BF1C0);
PPC_FUNC(sub_825BF1C0)
{
    if (!Recording())
    {
        __imp__sub_825BF1C0(ctx, base);
        return;
    }
    const std::string path(reinterpret_cast<const char*>(base + ctx.r3.u32));
    std::vector<float> distances;
    {
        std::lock_guard lock(g_mutex);
        g_files.push_back(path);
        g_fileModels = 0;
    }
    t_inLoader = true;
    __imp__sub_825BF1C0(ctx, base);
    t_inLoader = false;
    // The distances this file gave its models, as the game parsed them, to compare with the text
    // of the IDE files (issue #34).
    {
        std::lock_guard lock(g_mutex);
        const uint16_t file = uint16_t(g_files.size() - 1);
        std::vector<std::pair<uint16_t, float>> models;
        for (const auto& [info, model] : g_models)
            if (model.file == file)
                models.emplace_back(model.ordinal, model.distance);
        std::sort(models.begin(), models.end());
        for (const auto& [ordinal, distance] : models)
            distances.push_back(distance);
    }
    if (distances.empty())
        return;
    std::string head;
    for (size_t i = 0; i < distances.size() && i < 6; i++)
        head += fmt::format(" {:g}", distances[i]);
    std::sort(distances.begin(), distances.end());
    LOGF_IMPL(Utility, "DrawDistance", "{}: {} models, distance min {:g} p50 {:g} p90 {:g} max {:g}; first{}", path, distances.size(),
        distances.front(), distances[distances.size() / 2], distances[distances.size() * 9 / 10], distances.back(), head);
}

extern "C" PPC_FUNC(__imp__sub_825B97D8);
PPC_FUNC(sub_825B97D8)
{
    if (t_inLoader)
    {
        std::lock_guard lock(g_mutex);
        const float distance = std::bit_cast<float>(GuestU32(ctx.r3.u32 + 44));
        g_models[ctx.r3.u32] = Model{ distance, uint16_t(g_files.size() - 1), g_fileModels++ };
    }
    __imp__sub_825B97D8(ctx, base);
}

std::string DrawDistance::ModelSource(uint32_t modelInfo)
{
    std::lock_guard lock(g_mutex);
    const auto it = g_models.find(modelInfo);
    if (it == g_models.end())
        return "?";
    std::string file = g_files[it->second.file];
    if (const size_t slash = file.rfind('/'); slash != std::string::npos)
        file = file.substr(slash + 1);
    return fmt::format("{}#{} (IDE {:g})", file, it->second.ordinal, it->second.distance);
}

// Removed buildings in the game's lists (issue #7). With raised prop distances far more map
// objects are created and deleted while driving, and the game crashes within minutes: a
// building it already deleted (CBuilding, model index -1) is still in a list that the main
// thread (sub_824E1F48) or a worker task (sub_82221530) walks. Both look up the model info with
// index -1, read the word in front of the model table (13) and call through it. At 1x the race
// was never seen. The loops already have a "skip this entity" path; these mid-function hooks
// (recomp/config/*/recomp.toml) take it for removed entities. sub_82221530's path also clears the
// stale list entry.
bool GTA4_SkipRemovedEntity(PPCRegister& r31)
{
    const uint32_t entity = r31.u32;
    const int16_t model = int16_t(ByteSwap(*reinterpret_cast<const uint16_t*>(g_memory.base + entity + 46)));
    if (model != -1)
        return false;
    const uint32_t total = ++g_removedTotal;
    uint32_t count = 0;
    size_t unique = 0;
    {
        std::lock_guard lock(g_removedMutex);
        count = ++g_removedSkips[entity];
        unique = g_removedSkips.size();
    }
    if ((total & (total - 1)) == 0) // 1, 2, 4, 8, ...
        LOGF_IMPL(Utility, "DrawDistance", "skipped a removed building in a game list (entity 0x{:08X}, {} so far)", entity, total);
    if ((total % 4096) == 0)
        LOGF_IMPL(Utility, "DrawDistance", "removed skips {} ({} unique entities), last 0x{:08X} skipped {} times", total, unique, entity, count);
    if (count >= 16 && (count & (count - 1)) == 0)
        LOGF_IMPL(Utility, "DrawDistance", "removed entity 0x{:08X} is still in a game list (skipped {} times)", entity, count);
    return true;
}

// sub_824E1F48 walks a singly linked list { entity, next } whose head is at *(r4). Its midasm
// skip path (GTA4_SkipRemovedEntity) leaves the removed node in the list; unlink it here so a
// long raised-distance session does not keep paying for (and growing) the stale entries.
void StreamTraceRangeTest(uint32_t focus, uint32_t head); // gta4_streaming_trace.cpp

extern "C" PPC_FUNC(__imp__sub_824E1F48);
PPC_FUNC(sub_824E1F48)
{
    StreamTraceRangeTest(ctx.r3.u32, ctx.r4.u32);
    static const bool s_unlink = Debug::Get("DRAWDIST_NO_UNLINK") == nullptr;
    if (s_unlink)
    {
        const uint32_t head = ctx.r4.u32;
        if (GuestReadable(head, 4))
        {
            uint32_t location = head;
            uint32_t node = GuestU32(location);
            uint32_t visited = 0, unlinked = 0;
            bool truncated = false;
            while (node != 0)
            {
                if (!GuestReadable(node, 8) || ++visited > 65536)
                {
                    truncated = true;
                    break;
                }
                const uint32_t entity = GuestU32(node);
                const uint32_t next = GuestU32(node + 4);
                if (GuestReadable(entity, 48) && int16_t(GuestU16(entity + 46)) == -1)
                {
                    *reinterpret_cast<be<uint32_t>*>(g_memory.base + location) = next;
                    ++unlinked;
                    node = next;
                    continue;
                }
                location = node + 4;
                node = next;
            }
            if (unlinked != 0)
            {
                const uint32_t total = g_removedUnlinked.fetch_add(unlinked) + unlinked;
                if ((total & (total - 1)) == 0)
                    LOGF_IMPL(Utility, "DrawDistance", "unlinked {} removed entities from the main list ({} total)", unlinked, total);
            }
            if (truncated)
            {
                static std::atomic<int> s_warn{ 0 };
                if (s_warn.fetch_add(1) < 5)
                    LOGF_IMPL(Utility, "DrawDistance", "main list walk stopped after {} nodes (unlinked {}, head 0x{:08X})", visited, unlinked, head);
            }
        }
    }
    __imp__sub_824E1F48(ctx, base);
}

// sub_828DC5A0 follows the 16-bit index chain of one LOD entry (array +112, head at entry +26).
// A repeated index makes it spin; the 2026-11-24 loading-screen hang was here (0x828DC5F4).
// Stop on a repeat or an unreadable node, log the chain and return a safe distance.
extern "C" PPC_FUNC(__imp__sub_828DC5A0);
PPC_FUNC(sub_828DC5A0)
{
    static const bool s_guard = Debug::Get("DRAWDIST_NO_CHAIN_GUARD") == nullptr;
    if (s_guard)
    {
        const uint32_t object = ctx.r3.u32;
        const uint32_t entryIndex = ctx.r4.u32;
        if (GuestReadable(object, LodPool::kSize))
        {
            const uint32_t entries = GuestU32(object + LodPool::kSlots);
            const uint64_t entry64 = uint64_t(entries) + uint64_t(entryIndex) * 64;
            const uint32_t array = GuestU32(object + LodPool::kNodes);
            if (entry64 <= 0xFFFFFFFFull && GuestReadable(uint32_t(entry64), 28))
            {
                const uint32_t entry = uint32_t(entry64);
                const uint32_t head = GuestU16(entry + 26);
                uint32_t index = head;
                thread_local std::array<uint32_t, 65536> seen{};
                thread_local uint32_t generation = 0;
                if (++generation == 0)
                {
                    seen.fill(0);
                    generation = 1;
                }
                uint32_t length = 0, repeated = 0;
                bool corrupt = false, unreadable = false;
                while (index != 0xFFFF)
                {
                    if (seen[index] == generation)
                    {
                        repeated = index;
                        corrupt = true;
                        break;
                    }
                    seen[index] = generation;
                    if (++length >= 65536)
                    {
                        corrupt = true;
                        break;
                    }
                    const uint64_t node64 = uint64_t(array) + uint64_t(index) * 8;
                    if (node64 > 0xFFFFFFFFull || !GuestReadable(uint32_t(node64), 8))
                    {
                        unreadable = true;
                        corrupt = true;
                        break;
                    }
                    index = GuestU16(uint32_t(node64));
                }
                if (corrupt)
                {
                    static std::atomic<int> s_logs{ 0 };
                    if (s_logs.fetch_add(1) < 5)
                        LOGF_IMPL(Utility, "DrawDistance", "chain stop obj=0x{:08X} entry={} head=0x{:X} length={} repeat=0x{:X} array=0x{:08X} unreadable={}",
                            object, entryIndex, head, length, repeated, array, unreadable);
                    ctx.f1.f64 = 0.0;
                    return;
                }
                if (length >= 4096)
                {
                    static std::atomic<int> s_long{ 0 };
                    if (s_long.fetch_add(1) < 5)
                        LOGF_IMPL(Utility, "DrawDistance", "long chain obj=0x{:08X} entry={} length={} head=0x{:X}", object, entryIndex, length, head);
                }
            }
        }
    }
    __imp__sub_828DC5A0(ctx, base);
}
