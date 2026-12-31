#include <stdafx.h>
#include "gta4_bounds_store.h"

#ifdef RELIBERTY_DEBUG_TOOLS

#include "gta4_lod_pool.h"
#include <cpu/ppc_context.h>
#include <kernel/memory.h>
#include <os/logger.h>
#include <user/config.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace
{
    constexpr uint32_t kPoolGlobal = GuestAddress(0x8302D63C);
    constexpr uint32_t kBoundsModuleGlobal = GuestAddress(0x82A3D6FC);
    constexpr uint32_t kChainManagerGlobal = GuestAddress(0x8312F1C4);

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

    struct SlotState
    {
        uint32_t data;
        uint32_t array;
        bool alive;
    };

    std::mutex g_slotMutex;
    std::unordered_map<uint32_t, SlotState> g_slots;
    std::atomic<uint32_t> g_slotLoads{ 0 };
    std::atomic<uint32_t> g_slotDestroys{ 0 };
    std::atomic<uint32_t> g_slotLiveReloads{ 0 };
    std::atomic<uint32_t> g_slotDuplicates{ 0 };

    struct ChildRecord
    {
        uint32_t vtable;
        uint32_t slot;
    };

    std::mutex g_childMutex;
    std::unordered_map<uint32_t, ChildRecord> g_destroyedChildren;
    std::unordered_map<uint32_t, uint32_t> g_liveChildren;
    std::atomic<uint32_t> g_childAllocations{ 0 };
    std::atomic<uint32_t> g_childDestroys{ 0 };
    std::atomic<uint32_t> g_childDuplicates{ 0 };
    std::atomic<uint32_t> g_childDestroyedWhileLoaded{ 0 };

    bool SlotGuard()
    {
        static const bool enabled = Debug::kEnabled && Debug::Get("BOUNDS_NO_SLOT_GUARD") == nullptr;
        return enabled;
    }

    bool ChildGuard()
    {
        static const bool enabled = Debug::kEnabled && Debug::Get("BOUNDS_NO_CHILD_GUARD") == nullptr;
        return enabled;
    }

    bool ClearArray()
    {
        static const bool enabled = Debug::kEnabled && Debug::Get("BOUNDS_NO_CLEAR_ARRAY") == nullptr;
        return enabled;
    }

    uint32_t ThreadId()
    {
        return uint32_t(std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xFFFF);
    }

    std::string GuestStack(PPCContext& ctx)
    {
        std::string stack;
        uint32_t sp = ctx.r1.u32;
        for (int i = 0; i < 6; i++)
        {
            if ((sp & 3) || sp < 0x10000 || sp > 0xDFFFFFFCu)
                break;
            const uint32_t next = ByteSwap(*reinterpret_cast<uint32_t*>(g_memory.base + sp));
            if (next <= sp || (next & 3) || next > 0xDFFFFFFCu)
                break;
            stack += fmt::format(" 0x{:08X}", ByteSwap(*reinterpret_cast<uint32_t*>(g_memory.base + next - 8)));
            sp = next;
        }
        return stack;
    }

    bool Pool(uint32_t& base, uint32_t& size, uint32_t& stride)
    {
        const uint32_t pool = GuestU32(kPoolGlobal);
        if (!GuestReadable(pool, 16))
            return false;
        base = GuestU32(pool + 0);
        size = GuestU32(pool + 8);
        stride = GuestU32(pool + 12);
        if (size == 0 || size > 4096 || stride < 64 || !GuestReadable(base, size * stride))
            return false;
        return true;
    }

    bool PoolElement(uint32_t slot, uint32_t& element)
    {
        uint32_t base = 0, size = 0, stride = 0;
        if (!Pool(base, size, stride) || slot >= size)
            return false;
        element = base + slot * stride;
        return GuestReadable(element, 56);
    }

    void RecordChildren(uint32_t slot, uint32_t data, uint32_t array)
    {
        if (!GuestReadable(data, 148) || array == 0)
            return;
        const uint32_t type = GuestU32(data + 4) & 0xFF;
        uint32_t count = 1;
        if (type == 12)
            count = GuestU16(data + 146);
        if (count > 4096 || !GuestReadable(array, count * 4))
            return;
        std::lock_guard lock(g_childMutex);
        for (uint32_t i = 0; i < count; i++)
        {
            const uint32_t child = GuestU32(array + i * 4);
            if (child != 0)
                g_liveChildren[child] = slot;
        }
    }
}

extern "C" PPC_FUNC(__imp__sub_82644AE8);
PPC_FUNC(sub_82644AE8)
{
    const uint32_t slot = ctx.r3.u32;
    const uint32_t resource = ctx.r4.u32;
    uint32_t element = 0;
    bool live = false;
    uint32_t oldData = 0, oldArray = 0;

    if (PoolElement(slot, element))
    {
        std::lock_guard lock(g_slotMutex);
        auto it = g_slots.find(slot);
        oldData = GuestU32(element);
        oldArray = GuestU32(element + 48);
        live = it != g_slots.end() && it->second.alive && oldData != 0;
        if (live && oldData != resource)
        {
            const uint32_t count = ++g_slotLiveReloads;
            if (count <= 20 || (count & (count - 1)) == 0)
                LOGF_IMPL(Utility, "BoundsStore", "slot {} reloaded while loaded: data 0x{:08X} -> 0x{:08X}, array 0x{:08X}, {} so far",
                    slot, oldData, resource, oldArray, count);
        }
    }

    __imp__sub_82644AE8(ctx, base);

    if (PoolElement(slot, element))
    {
        std::lock_guard lock(g_slotMutex);
        SlotState& state = g_slots[slot];
        state.data = GuestU32(element);
        state.array = GuestU32(element + 48);
        state.alive = state.data != 0;
        const uint32_t count = ++g_slotLoads;
        if ((count & (count - 1)) == 0)
            LOGF_IMPL(Utility, "BoundsStore", "slot {} load {} ({} slots tracked)", slot, count, g_slots.size());
        if (state.alive)
            RecordChildren(slot, state.data, state.array);
        if (state.alive && GuestReadable(state.data, 148))
        {
            const uint32_t type = GuestU32(state.data + 4) & 0xFF;
            const uint32_t children = type == 12 ? GuestU16(state.data + 146) : 0;
            if (live && oldData == state.data && oldArray != 0 && state.array != oldArray)
                LOGF_IMPL(Utility, "BoundsStore", "slot {} array replaced 0x{:08X} -> 0x{:08X} without unload", slot, oldArray, state.array);
            if (children != 0)
            {
                static std::atomic<uint32_t> s_logs{ 0 };
                const uint32_t logs = ++s_logs;
                if (logs <= 10)
                    LOGF_IMPL(Utility, "BoundsStore", "slot {} data 0x{:08X} type {} children {} array 0x{:08X}",
                        slot, state.data, type, children, state.array);
            }
        }
    }
}

extern "C" PPC_FUNC(__imp__sub_82643F20);
PPC_FUNC(sub_82643F20)
{
    const uint32_t slot = ctx.r3.u32;
    uint32_t element = 0;
    uint32_t data = 0, array = 0;
    bool repeated = false;

    if (!PoolElement(slot, element))
    {
        static std::atomic<uint32_t> s_badSlot{ 0 };
        if (s_badSlot.fetch_add(1) < 10)
            LOGF_IMPL(Warning, "BoundsStore", "destroy with out-of-range slot {} t={} lr 0x{:08X}", slot, ThreadId(), uint32_t(ctx.lr));
    }
    else
    {
        std::lock_guard lock(g_slotMutex);
        data = GuestU32(element);
        array = GuestU32(element + 48);
        auto it = g_slots.find(slot);
        if (it != g_slots.end() && !it->second.alive && it->second.data == data && it->second.array == array && data != 0)
        {
            repeated = true;
            const uint32_t count = ++g_slotDuplicates;
            if (count <= 20 || (count & (count - 1)) == 0)
                LOGF_IMPL(Utility, "BoundsStore", "slot {} destroyed twice: data 0x{:08X} array 0x{:08X} t={} lr 0x{:08X}{} ({} so far)",
                    slot, data, array, ThreadId(), uint32_t(ctx.lr), GuestStack(ctx), count);
        }
        else
        {
            SlotState& state = g_slots[slot];
            if (it == g_slots.end() || it->second.data != data || it->second.array != array)
            {
                static std::atomic<uint32_t> s_unknown{ 0 };
                const uint32_t count = ++s_unknown;
                if (count <= 10)
                    LOGF_IMPL(Utility, "BoundsStore", "slot {} destroy of untracked state: data 0x{:08X} array 0x{:08X} lr 0x{:08X}",
                        slot, data, array, uint32_t(ctx.lr));
            }
            state.data = data;
            state.array = array;
            state.alive = false;
        }
    }

    if (repeated && SlotGuard())
        return;

    __imp__sub_82643F20(ctx, base);

    if (PoolElement(slot, element))
    {
        std::lock_guard lock(g_slotMutex);
        if (ClearArray() && array != 0 && data != 0 && GuestU32(element) == data && GuestU32(element + 48) == array)
            *reinterpret_cast<be<uint32_t>*>(g_memory.base + element + 48) = 0;
        const uint32_t count = ++g_slotDestroys;
        if ((count & (count - 1)) == 0 || count <= 8)
            LOGF_IMPL(Utility, "BoundsStore", "slot {} destroy {} (data 0x{:08X}, array 0x{:08X}, t={}, lr 0x{:08X}{})",
                slot, count, data, array, ThreadId(), uint32_t(ctx.lr), GuestStack(ctx));
    }
}

extern "C" PPC_FUNC(__imp__sub_82643D58);
PPC_FUNC(sub_82643D58)
{
    const uint32_t address = ctx.r3.u32;
    bool repeated = false;
    uint32_t vtable = 0, type = 0, index = 0, child = 0, slot = 0xFFFFFFFF;

    if (GuestReadable(address, 16))
    {
        vtable = GuestU32(address + 0);
        type = GuestU32(address + 4);
        index = GuestU16(address + 8);
        child = GuestU32(address + 12);

        std::lock_guard lock(g_childMutex);
        auto live = g_liveChildren.find(address);
        if (live != g_liveChildren.end())
        {
            slot = live->second;
            g_liveChildren.erase(live);
        }
        auto it = g_destroyedChildren.find(address);
        if (it != g_destroyedChildren.end())
        {
            repeated = true;
            slot = it->second.slot;
            const uint32_t count = ++g_childDuplicates;
            if (count <= 20 || (count & (count - 1)) == 0)
                LOGF_IMPL(Utility, "BoundsStore", "bound 0x{:08X} destroyed twice: slot {} vtable 0x{:08X} index {} child 0x{:08X} t={} lr 0x{:08X}{} ({} so far)",
                    address, slot, vtable, index, child, ThreadId(), uint32_t(ctx.lr), GuestStack(ctx), count);
        }
        else
        {
            g_destroyedChildren.emplace(address, ChildRecord{ vtable, slot });
            const uint32_t count = ++g_childDestroys;
            if ((count & (count - 1)) == 0)
                LOGF_IMPL(Utility, "BoundsStore", "bound destroy {} (0x{:08X} slot {} vtable 0x{:08X})", count, address, slot, vtable);
        }
    }

    if (slot != 0xFFFFFFFF)
    {
        std::lock_guard lock(g_slotMutex);
        auto state = g_slots.find(slot);
        if (state != g_slots.end() && state->second.alive)
        {
            const uint32_t count = ++g_childDestroyedWhileLoaded;
            if (count <= 20 || (count & (count - 1)) == 0)
                LOGF_IMPL(Utility, "BoundsStore", "bound 0x{:08X} destroyed while slot {} is still loaded (t={} lr 0x{:08X}{})",
                    address, slot, ThreadId(), uint32_t(ctx.lr), GuestStack(ctx));
        }
    }

    if (repeated && ChildGuard())
        return;

    __imp__sub_82643D58(ctx, base);
}

extern "C" PPC_FUNC(__imp__sub_82644278);
PPC_FUNC(sub_82644278)
{
    __imp__sub_82644278(ctx, base);
    const uint32_t address = ctx.r3.u32;
    if (!GuestReadable(address, 16))
        return;

    std::lock_guard lock(g_childMutex);
    g_destroyedChildren.erase(address);
    const uint32_t count = ++g_childAllocations;
    if ((count & (count - 1)) == 0)
        LOGF_IMPL(Utility, "BoundsStore", "bound alloc {} (0x{:08X} vtable 0x{:08X})", count, address, GuestU32(address));
}

void BoundsStore::Poll()
{
    static uint32_t frame = 0;
    if ((++frame % 300) != 0)
        return;

    uint32_t base = 0, size = 0, stride = 0;
    if (!Pool(base, size, stride))
        return;

    const uint32_t pool = GuestU32(kPoolGlobal);
    uint32_t used = 0, active = 0, tracked = 0, invalid = 0;
    std::lock_guard lock(g_slotMutex);
    for (uint32_t i = 0; i < size; i++)
    {
        const uint32_t flagsBase = GuestU32(pool + 4);
        if (!GuestReadable(flagsBase + i, 1))
        {
            ++invalid;
            continue;
        }
        const uint8_t flags = *reinterpret_cast<const uint8_t*>(g_memory.base + flagsBase + i);
        if (flags & 0x80)
            continue;
        ++used;
        const uint32_t element = base + i * stride;
        if (!GuestReadable(element, 56))
        {
            ++invalid;
            continue;
        }
        const uint32_t data = GuestU32(element);
        if (data == 0)
            continue;
        ++active;
        auto it = g_slots.find(i);
        if (it != g_slots.end() && it->second.alive && it->second.data == data)
            ++tracked;
    }

    const uint32_t module = GuestU32(kBoundsModuleGlobal);
    const uint32_t manager = GuestU32(kChainManagerGlobal);
    if (GuestReadable(manager, 192))
    {
        const uint32_t nodeCap = GuestU16(manager + LodPool::kCapacity);
        const uint32_t nodeUsed = GuestU16(manager + LodPool::kUsed);
        const uint32_t entryCap = GuestU16(manager + LodPool::kSlots - 4);
        const uint32_t entryUsed = GuestU16(manager + LodPool::kSlots - 2);
        static uint32_t s_lastNodeUsed = 0xFFFFFFFF, s_lastEntryUsed = 0xFFFFFFFF;
        if (nodeUsed != s_lastNodeUsed || entryUsed != s_lastEntryUsed)
        {
            LOGF_IMPL(Utility, "ChainPools", "nodes used {}/{} ({} free), entries used {}/{} ({} free)",
                nodeUsed, nodeCap, nodeCap >= nodeUsed ? nodeCap - nodeUsed : 0,
                entryUsed, entryCap, entryCap >= entryUsed ? entryCap - entryUsed : 0);
            s_lastNodeUsed = nodeUsed;
            s_lastEntryUsed = entryUsed;
        }
    }
    LOGF_IMPL(Utility, "BoundsStore", "pool {} slots: {} used, {} with data, {} tracked alive, {} invalid (module {}, loads {}, destroys {}, reloads {}, slot dups {}, child allocs {}, child destros {}, child dups {})",
        size, used, active, tracked, invalid, module, g_slotLoads.load(), g_slotDestroys.load(), g_slotLiveReloads.load(),
        g_slotDuplicates.load(), g_childAllocations.load(), g_childDestroys.load(), g_childDuplicates.load());
}

#else

void BoundsStore::Poll()
{
}

#endif
