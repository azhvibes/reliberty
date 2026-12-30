#include <stdafx.h>
#include "heap.h"
#include "memory.h"
#include "function.h"
#include "xdm.h"
#include <game_info.h>
#include <cpu/ppc_context.h>

// Guest memory layout:
//   0x00020000 - 0x7FC00000  virtual heap (o1heap)
//   0x7FC80000 - 0x7FCA0000  GPU registers (MMIO, plain memory here; see gpu/command_processor.cpp)
//   0x7FEA0000 - 0x80000000  XMA I/O
//   0x82000000 - 0x843D8000  executable image + recompiled function table
//   0xA0000000 - 0xC0000000  physical memory (512 MB, see Heap::AllocPhysical)
// The previous layout put the physical heap at 0x80000000-0xFFFFFFFF, which overlapped the
// executable image and the function table and made GPU addresses ambiguous.
constexpr size_t HEAP_BEGIN = 0x20000;
constexpr size_t HEAP_END = 0x7FC00000;

void Heap::Init()
{
    heap = o1heapInit(g_memory.Translate(HEAP_BEGIN), HEAP_END - HEAP_BEGIN);

    std::lock_guard lock(physicalMutex);
    physicalFree.clear();
    physicalUsed.clear();
    physicalRequested.clear();
    physicalCaller.clear();
    physicalFree.emplace(0, PhysicalSize);
}

// Physical offset for a pointer into any of the three physical views (0xA0000000, 0xC0000000,
// 0xE0000000 = physical + 0x1000), or UINT32_MAX if it is not physical memory.
static uint32_t PhysicalOffset(const void* ptr)
{
    const uint8_t* p = static_cast<const uint8_t*>(ptr);
    if (p < g_memory.base || p >= g_memory.base + PPC_MEMORY_SIZE)
        return UINT32_MAX;
    const uint64_t guest = uint64_t(p - g_memory.base);
    if (guest >= 0xA0000000 && guest < 0xC0000000) return uint32_t(guest - 0xA0000000);
    if (guest >= 0xC0000000 && guest < 0xE0000000) return uint32_t(guest - 0xC0000000);
    if (guest >= 0xE0000000) return uint32_t(guest - 0xE0000000 + 0x1000);
    return UINT32_MAX;
}

bool Heap::IsPhysical(const void* ptr) const
{
    return PhysicalOffset(ptr) != UINT32_MAX;
}

void* Heap::Alloc(size_t size)
{
    std::lock_guard lock(mutex);

    void* ptr = o1heapAllocate(heap, std::max<size_t>(1, size));
    if (ptr == nullptr)
    {
        const O1HeapDiagnostics diag = o1heapGetDiagnostics(heap);
        std::fprintf(stderr,
            "[Heap] OOM (heap): request=%zu capacity=%zu allocated=%zu peak_allocated=%zu peak_request=%zu oom_count=%llu\n",
            size,
            diag.capacity,
            diag.allocated,
            diag.peak_allocated,
            diag.peak_request_size,
            static_cast<unsigned long long>(diag.oom_count));
        std::fflush(stderr);
    }

    return ptr;
}

void* Heap::AllocPhysical(size_t size, size_t alignment)
{
    size = std::max<size_t>(1, size);
    alignment = alignment == 0 ? 0x1000 : std::max<size_t>(16, alignment);
    const uint32_t blockSize = uint32_t((size + 15) & ~size_t(15));

    std::lock_guard lock(physicalMutex);

    // First fit over the address-ordered free list.
    for (auto it = physicalFree.begin(); it != physicalFree.end(); ++it)
    {
        const uint32_t freeBegin = it->first;
        const uint32_t freeEnd = it->first + it->second;
        const uint32_t start = uint32_t((size_t(freeBegin) + alignment - 1) & ~(alignment - 1));
        if (start < freeBegin || size_t(start) + blockSize > freeEnd)
            continue;

        physicalFree.erase(it);
        if (start > freeBegin)
            physicalFree.emplace(freeBegin, start - freeBegin);
        if (start + blockSize < freeEnd)
            physicalFree.emplace(start + blockSize, freeEnd - (start + blockSize));

        physicalUsed[start] = { start, blockSize };
        physicalRequested[start] = uint32_t(size);
        uint32_t caller = g_ppcContext ? uint32_t(g_ppcContext->lr) : 0;
        // The XDK physical alloc wrapper (96-byte frame): attribute to its caller instead.
        if (caller == g_game.physicalAllocReturn)
            caller = ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.base + uint32_t(g_ppcContext->r1.u32 + 96 - 8)));
        physicalCaller[start] = caller;
        physicalInUse += blockSize;
        physicalAllocCount++;

        const auto now = std::chrono::steady_clock::now();
        if (now - physicalLastReport > std::chrono::seconds(15))
        {
            physicalLastReport = now;
            std::fprintf(stderr, "[Heap] physical: %u MB in use, %llu allocs, %llu frees, %llu unknown frees\n",
                uint32_t(physicalInUse >> 20), (unsigned long long)physicalAllocCount,
                (unsigned long long)physicalFreeCount, (unsigned long long)physicalFreeMisses);
            std::unordered_map<uint32_t, std::pair<uint64_t, uint32_t>> byCaller;
            for (auto& [offset, requested] : physicalRequested)
            {
                auto& entry = byCaller[physicalCaller[offset]];
                entry.first += requested;
                entry.second++;
            }
            std::vector<std::pair<uint32_t, std::pair<uint64_t, uint32_t>>> sorted(byCaller.begin(), byCaller.end());
            std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.second.first > b.second.first; });
            for (size_t i = 0; i < sorted.size() && i < 4; i++)
                std::fprintf(stderr, "[Heap]   0x%08X: %llu KB / %u\n", sorted[i].first,
                    (unsigned long long)(sorted[i].second.first >> 10), sorted[i].second.second);
        }
        return g_memory.Translate(PhysicalBase + start);
    }

    size_t freeTotal = 0, largest = 0;
    for (auto& [offset, freeSize] : physicalFree)
    {
        freeTotal += freeSize;
        largest = std::max<size_t>(largest, freeSize);
    }
    std::fprintf(stderr, "[Heap] OOM (physical): request=%zu align=%zu free=%zu largest=%zu blocks=%zu\n",
        size, alignment, freeTotal, largest, physicalFree.size());

    // Once: which guest call sites hold the physical memory.
    static bool s_dumped = false;
    if (!s_dumped)
    {
        s_dumped = true;
        std::unordered_map<uint32_t, std::pair<uint64_t, uint32_t>> byCaller; // lr -> (bytes, count)
        for (auto& [offset, requested] : physicalRequested)
        {
            auto& entry = byCaller[physicalCaller[offset]];
            entry.first += requested;
            entry.second++;
        }
        std::vector<std::pair<uint32_t, std::pair<uint64_t, uint32_t>>> sorted(byCaller.begin(), byCaller.end());
        std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.second.first > b.second.first; });
        for (size_t i = 0; i < sorted.size() && i < 20; i++)
            std::fprintf(stderr, "[Heap]   caller 0x%08X: %llu KB in %u blocks\n", sorted[i].first,
                (unsigned long long)(sorted[i].second.first >> 10), sorted[i].second.second);
    }
    std::fflush(stderr);
    return nullptr;
}

void Heap::Free(void* ptr)
{
    if (ptr == nullptr)
        return;

    if (IsPhysical(ptr))
    {
        std::lock_guard lock(physicalMutex);
        const uint32_t offset = PhysicalOffset(ptr);
        auto used = physicalUsed.find(offset);
        if (used == physicalUsed.end())
        {
            if (++physicalFreeMisses <= 20)
                std::fprintf(stderr, "[Heap] free of unknown physical block 0x%08X (lr 0x%08X)\n",
                    uint32_t(static_cast<const uint8_t*>(ptr) - g_memory.base), g_ppcContext ? uint32_t(g_ppcContext->lr) : 0);
            return;
        }
        physicalInUse -= used->second.second;
        physicalFreeCount++;

        uint32_t begin = used->second.first;
        uint32_t end = begin + used->second.second;
        physicalUsed.erase(used);
        physicalRequested.erase(offset);
        physicalCaller.erase(offset);

        // Coalesce with the neighbouring free blocks.
        auto next = physicalFree.lower_bound(begin);
        if (next != physicalFree.end() && next->first == end)
        {
            end += next->second;
            next = physicalFree.erase(next);
        }
        if (next != physicalFree.begin())
        {
            auto prev = std::prev(next);
            if (prev->first + prev->second == begin)
            {
                begin = prev->first;
                physicalFree.erase(prev);
            }
        }
        physicalFree.emplace(begin, end - begin);
    }
    else
    {
        std::lock_guard lock(mutex);
        o1heapFree(heap, ptr);
    }
}

size_t Heap::Size(void* ptr)
{
    if (ptr && IsPhysical(ptr))
    {
        std::lock_guard lock(physicalMutex);
        const uint32_t offset = PhysicalOffset(ptr);
        auto it = physicalRequested.find(offset);
        return it != physicalRequested.end() ? it->second : 0;
    }

    if (ptr)
        return *((size_t*)ptr - 2) - O1HEAP_ALIGNMENT; // relies on fragment header in o1heap.c

    return 0;
}

uint32_t RtlAllocateHeap(uint32_t heapHandle, uint32_t flags, uint32_t size)
{
    void* ptr = g_userHeap.Alloc(size);
    if ((flags & 0x8) != 0)
        memset(ptr, 0, size);

    assert(ptr);
    return g_memory.MapVirtual(ptr);
}

uint32_t RtlReAllocateHeap(uint32_t heapHandle, uint32_t flags, uint32_t memoryPointer, uint32_t size)
{
    void* ptr = g_userHeap.Alloc(size);
    if ((flags & 0x8) != 0)
        memset(ptr, 0, size);

    if (memoryPointer != 0)
    {
        void* oldPtr = g_memory.Translate(memoryPointer);
        memcpy(ptr, oldPtr, std::min<size_t>(size, g_userHeap.Size(oldPtr)));
        g_userHeap.Free(oldPtr);
    }

    assert(ptr);
    return g_memory.MapVirtual(ptr);
}

uint32_t RtlFreeHeap(uint32_t heapHandle, uint32_t flags, uint32_t memoryPointer)
{
    if (memoryPointer != NULL)
        g_userHeap.Free(g_memory.Translate(memoryPointer));

    return true;
}

uint32_t RtlSizeHeap(uint32_t heapHandle, uint32_t flags, uint32_t memoryPointer)
{
    if (memoryPointer != NULL)
        return (uint32_t)g_userHeap.Size(g_memory.Translate(memoryPointer));

    return 0;
}

uint32_t XAllocMem(uint32_t size, uint32_t flags)
{
    void* ptr = (flags & 0x80000000) != 0 ?
        g_userHeap.AllocPhysical(size, (1ull << ((flags >> 24) & 0xF))) :
        g_userHeap.Alloc(size);

    if ((flags & 0x40000000) != 0)
        memset(ptr, 0, size);

    assert(ptr);
    return g_memory.MapVirtual(ptr);
}

void XFreeMem(uint32_t baseAddress, uint32_t flags)
{
    if (baseAddress != NULL)
        g_userHeap.Free(g_memory.Translate(baseAddress));
}

uint32_t XVirtualAlloc(void *lpAddress, unsigned int dwSize, unsigned int flAllocationType, unsigned int flProtect)
{
    assert(!lpAddress);
    return g_memory.MapVirtual(g_userHeap.Alloc(dwSize));
}

uint32_t XVirtualFree(uint32_t lpAddress, unsigned int dwSize, unsigned int dwFreeType)
{
    if ((dwFreeType & 0x8000) != 0 && dwSize)
        return FALSE;

    if (lpAddress)
        g_userHeap.Free(g_memory.Translate(lpAddress));

    return TRUE;
}
