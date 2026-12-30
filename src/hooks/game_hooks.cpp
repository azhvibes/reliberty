// Hooks on the game's own code that belong to no feature in patches/: error screens that are skipped
// and guards against corrupt objects.
#include <stdafx.h>
#include <kernel/function.h>
#include <kernel/memory.h>
#include <os/logger.h>
#include <atomic>

// sub_82192100 is the dirty disc error screen, sub_829A1290 another caller of it.

// Hook sub_82192100 - skip dirty disc error UI and limit retries
PPC_FUNC(sub_82192100)
{
    static int count = 0;
    count++;
    
    if (count <= 5)
    {
        LOGF_IMPL(Utility, "GTA4_DirtyDisc", "sub_82192100 (dirty disc UI) called #{} - skipping", count);
    }
    
    // After too many calls, log and let game continue without crashing
    if (count >= 50)
    {
        LOG_UTILITY("[GTA4_DirtyDisc] Too many dirty disc errors - game may have issues loading files");
    }
    
    // Return without showing UI - just skip
}

// Hook sub_829A1290 - skip dirty disc caller
PPC_FUNC(sub_829A1290)
{
    static int count = 0;
    if (++count <= 3)
    {
        LOG_UTILITY("[GTA4] sub_829A1290 (dirty disc caller) - skipping");
    }
}

// Diagnostics: RAGE's per-thread allocator entry (operator new). TLS+1676 holds the current
// sysMemAllocator; vtable slot 2 is Allocate(size, align). Log allocations that land outside
// the guest heaps (which would mean a broken allocator object).
PPC_FUNC_IMPL(__imp__sub_8218BE28);
PPC_FUNC(sub_8218BE28)
{
    const uint32_t size = ctx.r3.u32;
    const uint32_t tls = ByteSwap(*reinterpret_cast<uint32_t*>(base + ctx.r13.u32));
    const uint32_t allocator = ByteSwap(*reinterpret_cast<uint32_t*>(base + tls + 1676));
    const uint32_t callerLr = uint32_t(ctx.lr);
    __imp__sub_8218BE28(ctx, base);
    const uint32_t result = ctx.r3.u32;

    const bool inHeap = (result >= 0x20000 && result < 0x7FC00000) || result >= 0xA0000000;
    if (!inHeap && result != 0)
    {
        static std::atomic<int> s_logged{ 0 };
        if (++s_logged <= 20)
        {
            const uint32_t vtable = allocator ? ByteSwap(*reinterpret_cast<uint32_t*>(base + allocator)) : 0;
            const uint32_t method = vtable ? ByteSwap(*reinterpret_cast<uint32_t*>(base + vtable + 8)) : 0;
            LOGF_IMPL(Utility, "GuestAlloc", "size=0x{:X} -> 0x{:08X} (outside heaps) allocator=0x{:08X} vtable=0x{:08X} Allocate=0x{:08X} tls=0x{:08X} lr=0x{:08X}",
                size, result, allocator, vtable, method, tls, callerLr);
        }
    }
}


// The small-block free (sub_827DA068) fills the user area with 0xDD using the size stored in the
// header at ptr-16. A header whose first word is not its own address is not a block from this
// heap: the retail error report is an empty return, and the free then paints the garbage size
// (the 0xCD uninitialized fill) across live objects. The other thread crashes in that paint.
// The same check the free already makes, except it does not continue.
PPC_FUNC_IMPL(__imp__sub_827DA068);
PPC_FUNC(sub_827DA068)
{
    const uint32_t ptr = ctx.r4.u32;
    if (ptr >= 0x10010 && ptr < 0xE0000000u)
    {
        const uint32_t header = ptr - 16;
        const uint32_t self = ByteSwap(*reinterpret_cast<uint32_t*>(base + header));
        if (self != header)
        {
            static std::atomic<int> s_logs{ 0 };
            if (s_logs.fetch_add(1) < 20)
            {
                const uint32_t size = ByteSwap(*reinterpret_cast<uint32_t*>(base + header + 4));
                std::string stack;
                uint32_t sp = ctx.r1.u32;
                for (int i = 0; i < 4; i++)
                {
                    if ((sp & 3) || sp < 0x10000 || sp > 0xDFFFFFFCu) break;
                    const uint32_t next = ByteSwap(*reinterpret_cast<uint32_t*>(base + sp));
                    if (next <= sp || (next & 3) || next > 0xDFFFFFFCu) break;
                    stack += fmt::format(" 0x{:08X}", ByteSwap(*reinterpret_cast<uint32_t*>(base + next - 8)));
                    sp = next;
                }
                LOGF_IMPL(Utility, "GuestFree", "skip bad header ptr=0x{:08X} self=0x{:08X} size=0x{:08X} lr=0x{:08X} stack{}",
                    ptr, self, size, uint32_t(ctx.lr), stack);
            }
            return;
        }
    }
    __imp__sub_827DA068(ctx, base);
}

// sub_828E29E8 scans two lists with an index it masks to 16 bits, then loops while the index is
// below the count. A count above 65535 can never be reached, so the scan never returns. The hung
// thread was in that loop: object 0xA44BB420, count at +64 was 0x828E0A58, index stuck at 0xA4DA.
// A count that does not fit the index is not a list this scan can walk. Treat it as empty.
PPC_FUNC_IMPL(__imp__sub_828E29E8);
PPC_FUNC(sub_828E29E8)
{
    const uint32_t obj = ctx.r3.u32;
    if (obj >= 0x10000 && obj < 0xE0000000u - 68)
    {
        uint32_t* const at56 = reinterpret_cast<uint32_t*>(base + obj + 56);
        uint32_t* const at64 = reinterpret_cast<uint32_t*>(base + obj + 64);
        const uint32_t count56 = ByteSwap(*at56);
        const uint32_t count64 = ByteSwap(*at64);
        if (count56 > 0xFFFF || count64 > 0xFFFF)
        {
            if (count56 > 0xFFFF) *at56 = 0;
            if (count64 > 0xFFFF) *at64 = 0;
            static std::atomic<int> s_logs{ 0 };
            if (s_logs.fetch_add(1) < 20)
            {
                LOGF_IMPL(Utility, "GuestList", "clamp runaway count obj=0x{:08X} at56=0x{:08X} at64=0x{:08X} lr=0x{:08X}",
                    obj, count56, count64, uint32_t(ctx.lr));
            }
        }
    }
    __imp__sub_828E29E8(ctx, base);
}
