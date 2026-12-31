// The LOD/link node pool (issue #21). A manager (e.g. 0xA4428290, global 0x8312F1C4) keeps
// 8-byte nodes { u16 next, u32 object|flags } at +112 and a stack of free 16-bit indices at
// +116: +38 is the capacity, +42 the stack top (stack[top..capacity) are free). sub_828DF0B8
// pops an index, sub_828D99B8 (one) and sub_828DC350 (a batch) push indices back, all under the
// critical section at 0x8312F198.
//
// The 2026-11-25 loading-screen hang: a node was released twice. Its index then sat twice on the
// stack, was handed out to two chains, and the free nodes 0 -> 0x260 -> 0x31A -> 0 formed a loop
// that no chain walker leaves (they only stop at 0xFFFF). sub_828D9DF0 spun in it; #17 and the
// sub_828DC5A0 guard cover two other walkers of the same chain, and about 18 functions walk it.
//
// The release wrappers take the same lock, check the index against the free part of the stack and
// drop a repeated release with its caller stack in the log (DRAWDIST_NO_NODE_GUARD: log only).
// EFLC keeps the free indices in a ring instead of a stack (gta4_lod_pool.h).
//
// sub_828D9DF0 also gets the seen-index stop of the other walkers, and sub_828DC4F8 (unlink from
// a slot's chain) skips a node it cannot find (both DRAWDIST_NO_CHAIN_GUARD).

#include <stdafx.h>
#include "gta4_lod_pool.h"
#include <cpu/ppc_context.h>
#include <kernel/memory.h>
#include <os/logger.h>
#include <user/config.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <thread>

PPC_EXTERN_FUNC(sub_827F1428); // scoped lock: r3 = lock object, r4 = critical section
PPC_EXTERN_FUNC(sub_827F1478); // release: r3 = lock object

namespace
{
    constexpr uint32_t kPoolLock = GuestAddress(0x8312F198);

    uint16_t GuestU16(uint32_t address)
    {
        return ByteSwap(*reinterpret_cast<const uint16_t*>(g_memory.base + address));
    }

    uint32_t GuestU8(uint32_t address)
    {
        return g_memory.base[address];
    }

    uint32_t GuestU32(uint32_t address)
    {
        return ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.base + address));
    }

    bool GuestReadable(uint32_t address, uint32_t size)
    {
        return address >= 0x10000 && uint64_t(address) + size <= 0x100000000ull;
    }

    bool NodeGuard()
    {
        static const bool enabled = Debug::Get("DRAWDIST_NO_NODE_GUARD") == nullptr;
        return enabled;
    }

    bool ChainGuard()
    {
        static const bool enabled = Debug::Get("DRAWDIST_NO_CHAIN_GUARD") == nullptr;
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
            const uint32_t next = GuestU32(sp);
            if (next <= sp || (next & 3) || next > 0xDFFFFFFCu)
                break;
            stack += fmt::format(" 0x{:08X}", GuestU32(next - 8));
            sp = next;
        }
        return stack;
    }

    // The free indices of a pool, read under the pool lock. thread_local: one 64K-bit set per thread.
    struct FreeSet
    {
        std::array<uint64_t, 1024> bits{};
        uint32_t capacity = 0;

        bool Load(uint32_t pool)
        {
            if (!GuestReadable(pool, LodPool::kSize))
                return false;
            capacity = GuestU16(pool + LodPool::kCapacity);
            const uint32_t used = GuestU16(pool + LodPool::kUsed);
            const uint32_t free = GuestU32(pool + LodPool::kFree);
            if (capacity == 0 || used > capacity || !GuestReadable(free, capacity * 2))
                return false;
            const uint32_t first = LodPool::kFreeRing ? GuestU32(pool + LodPool::kFreeHead) : used;
            if (first > capacity)
                return false;
            bits.fill(0);
            for (uint32_t i = 0; i < capacity - used; i++)
                Set(GuestU16(free + (first + i) % capacity * 2));
            return true;
        }

        bool Test(uint32_t index) const { return (bits[index >> 6] >> (index & 63)) & 1; }
        void Set(uint32_t index) { bits[index >> 6] |= uint64_t(1) << (index & 63); }
    };

    thread_local FreeSet t_free;

    // Runs `body` with the pool's critical section held, on a guest frame below the caller's.
    template<typename Body>
    void WithPoolLock(PPCContext& ctx, uint8_t* base, Body&& body)
    {
        const PPCContext saved = ctx;
        ctx.r1.u32 = saved.r1.u32 - 128;
        *reinterpret_cast<be<uint32_t>*>(g_memory.base + ctx.r1.u32) = saved.r1.u32; // back chain
        const uint32_t lock = ctx.r1.u32 + 80;
        ctx.r3.u32 = lock;
        ctx.r4.u32 = kPoolLock;
        sub_827F1428(ctx, base);
        ctx.r3 = saved.r3;
        ctx.r4 = saved.r4;
        ctx.r5 = saved.r5;
        ctx.lr = saved.lr;
        body();
        ctx.r3.u32 = lock;
        sub_827F1478(ctx, base);
        ctx = saved;
    }

    void LogRepeat(PPCContext& ctx, uint32_t pool, uint32_t index, uint32_t batch)
    {
        static std::atomic<uint32_t> s_repeats{ 0 };
        const uint32_t count = ++s_repeats;
        if (count <= 20 || (count & (count - 1)) == 0)
            LOGF_IMPL(Utility, "DrawDistance", "node 0x{:X} of pool 0x{:08X} released while already free{} (t={} lr 0x{:08X}{}; {} so far{})",
                index, pool, batch != 0 ? fmt::format(" in a batch of {}", batch) : std::string(), ThreadId(), uint32_t(ctx.lr),
                GuestStack(ctx), count, NodeGuard() ? ", dropped" : "");
    }
}

extern "C" PPC_FUNC(__imp__sub_828D99B8);
PPC_FUNC(sub_828D99B8)
{
    const uint32_t pool = ctx.r3.u32;
    const uint32_t index = ctx.r4.u32 & 0xFFFF;
    WithPoolLock(ctx, base, [&]
    {
        if (t_free.Load(pool) && index < t_free.capacity && t_free.Test(index))
        {
            LogRepeat(ctx, pool, index, 0);
            if (NodeGuard())
                return;
        }
        __imp__sub_828D99B8(ctx, base);
    });
}

// r4 points at `count` (r5) u32 words whose low halves are node indices. The original calls
// through manager +148 (EFLC: +156) before it takes the lock, so the check runs under the lock and the
// original after it (a release on another thread in between is not caught).
extern "C" PPC_FUNC(__imp__sub_828DC350);
PPC_FUNC(sub_828DC350)
{
    const uint32_t pool = ctx.r3.u32;
    const uint32_t list = ctx.r4.u32;
    const int32_t count = ctx.r5.s32;
    uint32_t kept = uint32_t(count);
    WithPoolLock(ctx, base, [&]
    {
        if (count > 0 && count <= 65536 && GuestReadable(list, uint32_t(count) * 4) && t_free.Load(pool))
        {
            kept = 0;
            for (uint32_t i = 0; i < uint32_t(count); i++)
            {
                const uint32_t word = GuestU32(list + i * 4);
                const uint32_t index = word & 0xFFFF;
                if (index < t_free.capacity && t_free.Test(index))
                {
                    LogRepeat(ctx, pool, index, uint32_t(count));
                    if (NodeGuard())
                        continue;
                }
                if (index < t_free.capacity)
                    t_free.Set(index);
                *reinterpret_cast<be<uint32_t>*>(g_memory.base + list + kept * 4) = word;
                ++kept;
            }
        }
    });
    if (count > 0)
        ctx.r5.s64 = kept;
    __imp__sub_828DC350(ctx, base);
}

// sub_828D9DF0 (r3 = manager, r4 = entity) follows the chain from the node at entity +102 and
// calls sub_828CBED8 for each node until one matches (returns its index) or 0xFFFF (-1). This is
// the loop the 2026-11-25 hang spun in. Stop on a repeated index: return -1, as at the end.
extern "C" PPC_FUNC(__imp__sub_828D9DF0);
PPC_FUNC(sub_828D9DF0)
{
    if (ChainGuard())
    {
        const uint32_t manager = ctx.r3.u32;
        const uint32_t entity = ctx.r4.u32;
        if (GuestReadable(manager, 116) && GuestReadable(entity, 104))
        {
            const uint32_t array = GuestU32(manager + LodPool::kNodes);
            const uint64_t first = uint64_t(array) + uint64_t(GuestU16(entity + 102)) * 8;
            if (first + 8 <= 0x100000000ull && GuestReadable(uint32_t(first), 8))
            {
                thread_local std::array<uint32_t, 65536> seen{};
                thread_local uint32_t generation = 0;
                if (++generation == 0)
                {
                    seen.fill(0);
                    generation = 1;
                }
                uint32_t index = GuestU16(uint32_t(first));
                uint32_t length = 0;
                bool corrupt = false;
                while (index != 0xFFFF)
                {
                    const uint64_t node = uint64_t(array) + uint64_t(index) * 8;
                    if (seen[index] == generation || node + 8 > 0x100000000ull || !GuestReadable(uint32_t(node), 8))
                    {
                        corrupt = true;
                        break;
                    }
                    seen[index] = generation;
                    ++length;
                    index = GuestU16(uint32_t(node));
                }
                if (corrupt)
                {
                    static std::atomic<int> s_logs{ 0 };
                    if (s_logs.fetch_add(1) < 20)
                        LOGF_IMPL(Utility, "DrawDistance", "entity chain stop manager=0x{:08X} entity=0x{:08X} start=0x{:X} length={} repeat=0x{:X} array=0x{:08X}",
                            manager, entity, GuestU16(entity + 102), length, index, array);
                    ctx.r3.s64 = -1;
                    return;
                }
            }
        }
    }
    __imp__sub_828D9DF0(ctx, base);
}

// sub_828DC4F8 (r3 = manager, r4 = slot, r5 = node) unlinks a node from a slot's chain: the
// slots are 64 bytes at manager +132 (EFLC: +140) with the first index at +26 and a count byte at +25. It
// walks until the next index is r5 and checks neither 0xFFFF nor a repeat, so a node that is not
// in the chain spins forever (the 2026-11-25 15:14 freeze). Under the pool lock, walk the chain
// first; if r5 is not in it, skip the unlink and log it (DRAWDIST_NO_CHAIN_GUARD: off).
extern "C" PPC_FUNC(__imp__sub_828DC4F8);
PPC_FUNC(sub_828DC4F8)
{
    if (!ChainGuard())
    {
        __imp__sub_828DC4F8(ctx, base);
        return;
    }
    const uint32_t manager = ctx.r3.u32;
    const uint32_t slotIndex = ctx.r4.u32;
    const uint32_t target = ctx.r5.u32 & 0xFFFF;
    WithPoolLock(ctx, base, [&]
    {
        if (!GuestReadable(manager, LodPool::kSize))
        {
            __imp__sub_828DC4F8(ctx, base);
            return;
        }
        const uint32_t array = GuestU32(manager + LodPool::kNodes);
        const uint32_t capacity = GuestU16(manager + LodPool::kCapacity);
        const uint64_t slot = uint64_t(GuestU32(manager + LodPool::kSlots)) + uint64_t(slotIndex & 0x3FFFFFF) * 64;
        if (slot + 64 > 0x100000000ull || !GuestReadable(uint32_t(slot), 64) || capacity == 0 || !GuestReadable(array, capacity * 8))
        {
            __imp__sub_828DC4F8(ctx, base);
            return;
        }

        thread_local std::array<uint32_t, 65536> seen{};
        thread_local uint32_t generation = 0;
        if (++generation == 0)
        {
            seen.fill(0);
            generation = 1;
        }
        uint32_t index = GuestU16(uint32_t(slot) + 26);
        uint32_t length = 0;
        while (index != target)
        {
            if (index >= capacity || seen[index] == generation)
                break;
            seen[index] = generation;
            ++length;
            index = GuestU16(array + index * 8);
        }
        if (index == target)
        {
            __imp__sub_828DC4F8(ctx, base);
            return;
        }

        static std::atomic<uint32_t> s_stops{ 0 };
        const uint32_t count = ++s_stops;
        if (count <= 20 || (count & (count - 1)) == 0)
            LOGF_IMPL(Utility, "DrawDistance", "unlink stop: node 0x{:X} not in slot {} of manager 0x{:08X} (start 0x{:X}, {} nodes, then 0x{:X}{}; count {}, t={} lr 0x{:08X}{}; {} so far)",
                target, slotIndex, manager, GuestU16(uint32_t(slot) + 26), length, index,
                index == 0xFFFF ? " end" : index >= capacity ? " out of range" : " repeat", GuestU8(uint32_t(slot) + 25),
                ThreadId(), uint32_t(ctx.lr), GuestStack(ctx), count);
    });
}
