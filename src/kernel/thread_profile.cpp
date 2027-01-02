#include <stdafx.h>
#include "thread_profile.h"

#include <debugging/debug_options.h>
#include <kernel/memory.h>
#include <xxhash.h>
#include <os/logger.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#if defined(__linux__)
#include <pthread.h>
#include <time.h>
#endif

namespace
{
    using Clock = std::chrono::steady_clock;

    struct Totals
    {
        uint32_t count = 0;
        Clock::duration time{};
    };

    struct Site
    {
        ThreadProfile::Kind kind{};
        uint32_t frames[3]{}; // the call into the kernel, then its callers
        Totals totals;
    };

    uint32_t GuestU32(uint32_t address)
    {
        return ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.base + address));
    }

    // Return addresses of the two frames above `stack` (r1 of the kernel caller), 0 when the back
    // chain looks wrong.
    void Frames(uint32_t stack, uint32_t* out)
    {
        uint32_t sp = stack;
        for (int i = 0; i < 2; i++)
        {
            if ((sp & 3) || sp < 0x10000 || sp > 0xDFFFFFFCu)
                return;
            const uint32_t next = GuestU32(sp);
            if (next <= sp || (next & 3) || next > 0xDFFFFFFCu)
                return;
            out[i] = GuestU32(next - 8);
            sp = next;
        }
    }

    struct Profile
    {
        std::mutex lock;
        uint32_t entry = 0, argument = 0, argumentWord = 0;
        uint32_t index = 0;
#if defined(__linux__)
        clockid_t cpuClock{};
        bool haveCpuClock = false;
        int64_t cpuNsAtReport = 0;
#endif
        uint32_t reads = 0;
        uint64_t readBytes = 0;
        Clock::duration readTime{};
        Totals kinds[size_t(ThreadProfile::Kind::Count)];
        std::unordered_map<uint64_t, Site> callers;
        bool finished = false;
    };

    std::mutex g_registryLock;
    std::vector<Profile*> g_profiles; // never freed: a finished thread's profile stays, marked
    std::atomic<uint32_t> g_nextIndex{ 0 };

    struct Owner
    {
        Profile* profile = nullptr;
        ~Owner()
        {
            if (profile != nullptr)
            {
                std::lock_guard lock(profile->lock);
                profile->finished = true;
            }
        }
    };
    thread_local Owner t_owner;

    Profile& Current()
    {
        if (t_owner.profile == nullptr)
        {
            auto* profile = new Profile();
            profile->index = g_nextIndex++;
#if defined(__linux__)
            profile->haveCpuClock = pthread_getcpuclockid(pthread_self(), &profile->cpuClock) == 0;
#endif
            std::lock_guard lock(g_registryLock);
            g_profiles.push_back(profile);
            t_owner.profile = profile;
        }
        return *t_owner.profile;
    }

    double Ms(Clock::duration d)
    {
        return std::chrono::duration<double, std::milli>(d).count();
    }

    constexpr const char* kKindNames[] = { "sleep", "wait", "lock" };

    // Once a second, from whichever thread gets here first: one line per thread that did anything.
    void ReportIfDue()
    {
        static std::atomic<uint64_t> s_second{ 0 };
        const uint64_t second = SDL_GetTicks() / 1000;
        uint64_t previous = s_second.load(std::memory_order_relaxed);
        if (previous == second || !s_second.compare_exchange_strong(previous, second))
            return;
        if (previous == 0)
            return;

        std::vector<Profile*> profiles;
        {
            std::lock_guard lock(g_registryLock);
            profiles = g_profiles;
        }
        for (Profile* p : profiles)
        {
            std::lock_guard lock(p->lock);
            if (p->finished)
                continue;
            double cpuMs = -1.0;
#if defined(__linux__)
            if (p->haveCpuClock)
            {
                timespec ts{};
                if (clock_gettime(p->cpuClock, &ts) == 0)
                {
                    const int64_t ns = int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
                    cpuMs = double(ns - p->cpuNsAtReport) / 1e6;
                    p->cpuNsAtReport = ns;
                }
            }
#endif
            Clock::duration blocked{};
            for (const auto& k : p->kinds)
                blocked += k.time;
            if (p->reads == 0 && Ms(blocked) < 5.0 && cpuMs < 5.0)
            {
                p->callers.clear();
                continue;
            }

            std::string kinds;
            for (size_t i = 0; i < std::size(p->kinds); i++)
                if (p->kinds[i].count != 0)
                    kinds += fmt::format(" {} {:.0f} ms/{}", kKindNames[i], Ms(p->kinds[i].time), p->kinds[i].count);
            std::vector<const Site*> sites;
            for (const auto& [key, site] : p->callers)
                sites.push_back(&site);
            std::sort(sites.begin(), sites.end(), [](auto* a, auto* b) { return a->totals.time > b->totals.time; });
            std::string top;
            for (size_t i = 0; i < sites.size() && i < 4; i++)
                top += fmt::format(" {}@{:08X}<{:08X}<{:08X} {:.0f} ms/{}", kKindNames[size_t(sites[i]->kind)], sites[i]->frames[0],
                    sites[i]->frames[1], sites[i]->frames[2], Ms(sites[i]->totals.time), sites[i]->totals.count);
            LOGF_IMPL(Utility, "Threads", "t{} #{} entry {:08X}({:08X}: {:08X}): cpu {:.0f} ms, reads {} ({} KB, {:.1f} ms),{} |{}",
                second * 1000, p->index, p->entry, p->argument, p->argumentWord, cpuMs, p->reads, p->readBytes >> 10, Ms(p->readTime), kinds, top);

            p->reads = 0;
            p->readBytes = 0;
            p->readTime = {};
            for (auto& k : p->kinds)
                k = {};
            p->callers.clear();
        }
    }
}

bool ThreadProfile::Enabled()
{
    if (!Debug::kEnabled)
        return false;
    static const bool s_switch = Debug::Get("THREAD_LOG") != nullptr;
    static std::atomic<bool> s_live{ false };
    static std::atomic<uint64_t> s_checkedSecond{ ~0ull };
    if (s_switch)
        return true;
    const uint64_t second = SDL_GetTicks() / 1000;
    if (s_checkedSecond.exchange(second) != second)
    {
        std::error_code ec;
        s_live = Debug::LiveExists("thread_log");
    }
    return s_live;
}

void ThreadProfile::SetEntry(uint32_t function, uint32_t argument)
{
    if (!Debug::kEnabled)
        return;
    Profile& p = Current();
    std::lock_guard lock(p.lock);
    p.entry = function;
    p.argument = argument;
    // The CRT's thread trampoline takes a block whose first word is the real start routine.
    p.argumentWord = argument >= 0x10000 && argument <= 0xDFFFFFFCu && (argument & 3) == 0 ? GuestU32(argument) : 0;
}

void ThreadProfile::Read(uint32_t bytes, std::chrono::steady_clock::duration duration)
{
    if (!Enabled())
        return;
    {
        Profile& p = Current();
        std::lock_guard lock(p.lock);
        p.reads++;
        p.readBytes += bytes;
        p.readTime += duration;
    }
    ReportIfDue();
}

void ThreadProfile::Blocked(Kind kind, uint32_t caller, uint32_t stack, std::chrono::steady_clock::duration duration)
{
    uint32_t frames[3]{ caller, 0, 0 };
    Frames(stack, frames + 1);
    {
        Profile& p = Current();
        std::lock_guard lock(p.lock);
        auto& k = p.kinds[size_t(kind)];
        k.count++;
        k.time += duration;
        const uint64_t key = XXH3_64bits_withSeed(frames, sizeof(frames), uint64_t(kind));
        auto& c = p.callers[key];
        c.kind = kind;
        std::copy(std::begin(frames), std::end(frames), c.frames);
        c.totals.count++;
        c.totals.time += duration;
    }
    ReportIfDue();
}
