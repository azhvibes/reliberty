// The game's buddy heaps (issue #32). sub_8218C088 builds them at start: the 272 MB physical block
// (MmAllocatePhysicalMemoryEx 0x11000000 from 0x8218C13C) becomes a buddy allocator at 0x82AA18A8
// with 8 KB blocks (sub_827D9108: +4 base, +8 node array, +12 size, +16 block size, +20 the buddy
// tree). Vtable 0x82074AB4: [2] Allocate(size, align) sub_827D9180, [3] Free sub_827D9248, [6] size of
// an allocation, [7] used, [8] available, [9] largest free block (sub_827D92E8 / 9320 / 9358).
//
// Turning the camera away and back makes the game free models and stream them in again (draws
// come back in batches over ~0.75 s, at new addresses). RELIBERTY_HEAP_LOG: once a second per
// heap of this class a `[Heap] buddy` line (used, available, largest free block, allocations and
// failures since the last line), the first allocation failures with size and caller, and the
// callers of the used / available / largest getters (who budgets against this heap).

#include <stdafx.h>
#include <cpu/ppc_context.h>
#include <kernel/memory.h>
#include <os/logger.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <unordered_map>

extern "C" PPC_FUNC(__imp__sub_827D92E8); // used bytes: r3 = heap
extern "C" PPC_FUNC(__imp__sub_827D9320); // available bytes
extern "C" PPC_FUNC(__imp__sub_827D9358); // largest free block

namespace
{
    bool HeapLog()
    {
        static const bool enabled = Debug::Get("HEAP_LOG") != nullptr;
        return enabled;
    }

    struct HeapStats
    {
        uint32_t allocs = 0, frees = 0, fails = 0, largestFail = 0;
        std::chrono::steady_clock::time_point last{};
    };

    std::mutex g_lock;
    std::unordered_map<uint32_t, HeapStats> g_heaps;
    std::atomic<uint32_t> g_failsLogged{ 0 };

    uint32_t CallGetter(PPCContext& ctx, uint8_t* base, void (*getter)(PPCContext& __restrict, uint8_t*), uint32_t heap)
    {
        const PPCContext saved = ctx;
        ctx.r3.u64 = heap;
        getter(ctx, base);
        const uint32_t result = ctx.r3.u32;
        ctx = saved;
        return result;
    }

    void Report(PPCContext& ctx, uint8_t* base, uint32_t heap)
    {
        HeapStats stats;
        {
            std::lock_guard lock(g_lock);
            auto& h = g_heaps[heap];
            const auto now = std::chrono::steady_clock::now();
            if (now - h.last < std::chrono::seconds(1))
                return;
            h.last = now;
            stats = h;
            h.allocs = h.frees = h.fails = h.largestFail = 0;
        }
        const uint32_t used = CallGetter(ctx, base, __imp__sub_827D92E8, heap);
        const uint32_t available = CallGetter(ctx, base, __imp__sub_827D9320, heap);
        const uint32_t largest = CallGetter(ctx, base, __imp__sub_827D9358, heap);
        LOGF_IMPL(Utility, "Heap", "buddy 0x{:08X} t{}: used {} MB available {} MB largest free {} KB, {} allocs {} frees {} failed (largest {} KB)",
            heap, SDL_GetTicks(), used >> 20, available >> 20, largest >> 10, stats.allocs, stats.frees, stats.fails, stats.largestFail >> 10);
    }
}

extern "C" PPC_FUNC(__imp__sub_827D9180);
PPC_FUNC(sub_827D9180)
{
    if (!HeapLog())
    {
        __imp__sub_827D9180(ctx, base);
        return;
    }
    const uint32_t heap = ctx.r3.u32, size = ctx.r4.u32, lr = uint32_t(ctx.lr);
    __imp__sub_827D9180(ctx, base);
    const uint32_t result = ctx.r3.u32;
    {
        std::lock_guard lock(g_lock);
        auto& h = g_heaps[heap];
        ++h.allocs;
        if (result == 0)
        {
            ++h.fails;
            h.largestFail = std::max(h.largestFail, size);
        }
    }
    if (result == 0 && g_failsLogged.fetch_add(1, std::memory_order_relaxed) < 40)
        LOGF_IMPL(Utility, "Heap", "buddy 0x{:08X} t{}: allocation of {} KB failed (lr 0x{:08X})", heap, SDL_GetTicks(), size >> 10, lr);
    Report(ctx, base, heap);
    ctx.r3.u64 = result;
}

extern "C" PPC_FUNC(__imp__sub_827D9248);
PPC_FUNC(sub_827D9248)
{
    if (HeapLog() && ctx.r4.u32 != 0)
    {
        std::lock_guard lock(g_lock);
        ++g_heaps[ctx.r3.u32].frees;
    }
    __imp__sub_827D9248(ctx, base);
}

namespace
{
    void NoteGetter(const char* what, uint32_t heap, uint32_t lr, uint32_t value)
    {
        static std::mutex s_lock;
        static std::unordered_map<uint64_t, uint32_t> s_seen;
        std::lock_guard lock(s_lock);
        if (s_seen[(uint64_t(lr) << 32) | heap]++ == 0)
            LOGF_IMPL(Utility, "Heap", "buddy 0x{:08X} {} read by lr 0x{:08X}: {} KB", heap, what, lr, value >> 10);
    }
}

#define HEAP_GETTER(name, what) \
    extern "C" PPC_FUNC(__imp__##name); \
    PPC_FUNC(name) \
    { \
        const uint32_t heap = ctx.r3.u32, lr = uint32_t(ctx.lr); \
        __imp__##name(ctx, base); \
        if (HeapLog()) \
            NoteGetter(what, heap, lr, ctx.r3.u32); \
    }

HEAP_GETTER(sub_827D92E8, "used")
HEAP_GETTER(sub_827D9320, "available")
HEAP_GETTER(sub_827D9358, "largest free")

// The resource heap and streaming budget (issue #32). The console's budget leaves the heap
// thrashing: at the balcony of "Portrait of a Killer" it sits at 243 of 272 MB (221 MB streamed,
// ~22 MB other users), every turn of the camera frees models that come back over ~50 frames, and
// streaming reads ~5 MB/s while standing. The heap is grown at creation (sub_8218C088: the
// 0x11000000 block from sub_827D87F0, the 6-byte-per-node array from sub_827D87D8, the node count
// passed to sub_827D9108; node indices are 16 bit, so up to 65534 nodes) and the budget raised with
// it, 16 MB more than the growth so the heap's other users keep ~13 MB. The limit is not the host's
// memory but the guest's: physical memory is 512 MB (all of it GPU addressable, 29-bit addresses),
// the game uses ~449 MB of it with the console's sizes and 501 MB with these. Until issue #63 this
// was [Graphics] StreamingMemory (console / +40 MB / +52 MB); +52 MB is now always used.
namespace
{
    constexpr uint32_t kHeap = GuestAddress(0x82AA18A8);
    constexpr uint32_t kHeapSize = 0x11000000, kHeapBlock = 0x2000;
    constexpr uint32_t kExtraHeap = 52u << 20, kExtraBudget = 68u << 20;
}

extern "C" PPC_FUNC(__imp__sub_827D87D8);
PPC_FUNC(sub_827D87D8)
{
    if (uint32_t(ctx.lr) == GuestAddress(0x8218C0FC) && ctx.r3.u32 == (kHeapSize / kHeapBlock) * 6)
        ctx.r3.u64 = ((kHeapSize + kExtraHeap) / kHeapBlock) * 6;
    __imp__sub_827D87D8(ctx, base);
}

extern "C" PPC_FUNC(__imp__sub_827D87F0);
PPC_FUNC(sub_827D87F0)
{
    if (uint32_t(ctx.lr) == GuestAddress(0x8218C13C) && ctx.r3.u32 == kHeapSize)
        ctx.r3.u64 = kHeapSize + kExtraHeap;
    __imp__sub_827D87F0(ctx, base);
}

extern "C" PPC_FUNC(__imp__sub_827D9108);
PPC_FUNC(sub_827D9108)
{
    if (ctx.r3.u32 == kHeap && ctx.r5.u32 == kHeapBlock && ctx.r6.u32 == kHeapSize / kHeapBlock)
    {
        ctx.r6.u64 = (kHeapSize + kExtraHeap) / kHeapBlock;
        LOGF_IMPL(Utility, "Heap", "resource heap 0x{:08X}: {} MB (console {} MB), base 0x{:08X}", kHeap,
            (kHeapSize + kExtraHeap) >> 20, kHeapSize >> 20, ctx.r4.u32);
    }
    __imp__sub_827D9108(ctx, base);
}

// The streaming budgets. sub_821A8060 reads platform:/stream.ini (`virtual`, `physical`,
// `virtual_optimised`, `physical_optimised`, in KB; the _optimised ones win when set) and passes
// them to sub_824DF6F8 / sub_824DF780 with the streaming engine 0x82A2EEB4, which store
// min(value, heap used + available) at +32 (allocator 1) and +44 (allocator 3).
namespace
{
    void LogBudget(const char* what, uint32_t engine, uint32_t requested, uint32_t offset, uint8_t* base)
    {
        const uint32_t stored = ByteSwap(*reinterpret_cast<const uint32_t*>(base + engine + offset));
        LOGF_IMPL(Utility, "Heap", "streaming {} budget: stream.ini {} KB, stored {} KB (engine 0x{:08X} +{})", what, requested >> 10, stored >> 10, engine, offset);
    }
}

extern "C" PPC_FUNC(__imp__sub_824DF6F8);
PPC_FUNC(sub_824DF6F8)
{
    const uint32_t engine = ctx.r3.u32, requested = ctx.r4.u32;
    __imp__sub_824DF6F8(ctx, base);
    LogBudget("virtual", engine, requested, 32, base);
}

extern "C" PPC_FUNC(__imp__sub_824DF780);
PPC_FUNC(sub_824DF780)
{
    const uint32_t engine = ctx.r3.u32, requested = ctx.r4.u32;
    ctx.r4.u64 = ctx.r4.u32 + kExtraBudget;
    // RELIBERTY_STREAMING_BUDGET_MB=<n>: physical streaming budget in MB instead (A/B).
    if (const char* v = Debug::Get("STREAMING_BUDGET_MB"); v != nullptr && atoi(v) > 0)
        ctx.r4.u64 = uint32_t(atoi(v)) << 20;
    __imp__sub_824DF780(ctx, base);
    LogBudget("physical", engine, requested, 44, base);
}
