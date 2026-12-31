// Streaming request timing (issue #34). The game's file streamer queues requests of 1556 bytes
// (sub_827DEAF8 builds one and returns its id or -1; sub_827DE7B0 copies it into the reader's ring
// of 16 at 0x83101BA0 + device * 24944, which refuses a 16th): +0 file handle, +4 up to 128 chunks
// of 12 bytes, +1540 chunk count, +1548 completion callback, +1552 its argument. The reader thread
// (sub_827DE858) takes one at a time and runs it with sub_827DE1C0 (reads, then the callback).
// The usual callback (sub_82642308) signals the event at +12 of its argument: an entry of the
// streaming engine's ring of 8 (engine +12564, +36 head, +40 count). The main thread's
// sub_826430B0 takes finished entries off that ring in order, each through sub_82642F28 (the data
// becomes usable), until 8 ms (timebase at 49.875 MHz) have passed in that frame; sub_82643000
// drains the ring completely, polling with Sleep(10).
// RELIBERTY_STREAM_TRACE: per request the time queued -> read start -> read done (callback
// returned) -> processed by the main thread, one `[StreamTrace]` summary line per second (counts,
// averages and maxima of each step, the callbacks used, the processor's calls and their time); with
// `=all` also one line per request.

#include <stdafx.h>
#include <cpu/ppc_context.h>
#include <kernel/memory.h>
#include <os/logger.h>
#include <SDL3/SDL.h>
#include <patches/gta4_draw_distance.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <bit>
#include <cmath>
#include <cstdint>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace
{
    using Clock = std::chrono::steady_clock;

    int TraceMode()
    {
        static const int mode = []
        {
            const char* v = Debug::Get("STREAM_TRACE");
            return v == nullptr ? 0 : (strcmp(v, "all") == 0 ? 2 : 1);
        }();
        return mode;
    }

    uint32_t GuestU32(uint32_t address)
    {
        return ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.base + address));
    }

    double Ms(Clock::duration d)
    {
        return std::chrono::duration<double, std::milli>(d).count();
    }

    struct Pending
    {
        Clock::time_point queued{}, done{};
        uint32_t bytes = 0;
        bool read = false;
    };

    struct Stat
    {
        uint32_t n = 0;
        double sum = 0, max = 0;
        void Add(double v) { ++n; sum += v; max = std::max(max, v); }
        std::string Text() const { return fmt::format("{:.1f}/{:.1f}", n != 0 ? sum / n : 0.0, max); }
    };

    struct Second
    {
        uint64_t second = 0;
        uint32_t queued = 0, refused = 0, done = 0, processed = 0;
        Stat wait, read, toProcess, total;
        uint32_t frames = 0, framesBusy = 0;
        Stat frameTime;
        std::map<uint32_t, uint32_t> callbacks;
    };

    std::mutex g_lock;
    std::unordered_map<uint64_t, Pending> g_pending; // (callback << 32 | argument)
    Second g_second;

    void Flush(uint64_t second)
    {
        if (second == g_second.second)
            return;
        if (g_second.queued != 0 || g_second.done != 0)
        {
            std::string callbacks;
            for (const auto& [cb, n] : g_second.callbacks)
                callbacks += fmt::format(" {:08X}:{}", cb, n);
            LOGF_IMPL(Utility, "StreamTrace", "t{} queued {} refused {} read {} processed {}, ms avg/max: wait for reader {} read {} read->processed {} total {}, processor frames {} with work {} time {}, in flight {}, callbacks{}",
                g_second.second * 1000, g_second.queued, g_second.refused, g_second.done, g_second.processed, g_second.wait.Text(),
                g_second.read.Text(), g_second.toProcess.Text(), g_second.total.Text(), g_second.frames, g_second.framesBusy,
                g_second.frameTime.Text(), g_pending.size(), callbacks);
        }
        g_second = {};
        g_second.second = second;
    }
}

extern "C" PPC_FUNC(__imp__sub_827DEAF8);
PPC_FUNC(sub_827DEAF8)
{
    if (TraceMode() == 0)
    {
        __imp__sub_827DEAF8(ctx, base);
        return;
    }
    const uint32_t chunks = ctx.r4.u32, count = ctx.r5.u32, callback = ctx.r7.u32, argument = ctx.r8.u32;
    uint32_t bytes = 0;
    for (uint32_t i = 0; i < count && i < 128; i++)
        bytes += GuestU32(chunks + i * 12 + 8);
    const auto now = Clock::now();
    __imp__sub_827DEAF8(ctx, base);
    const bool refused = int32_t(ctx.r3.u32) == -1;
    std::lock_guard lock(g_lock);
    Flush(SDL_GetTicks() / 1000);
    if (refused)
    {
        ++g_second.refused;
        return;
    }
    ++g_second.queued;
    g_pending[(uint64_t(callback) << 32) | argument] = { now, {}, bytes };
    if (TraceMode() == 2)
        LOGF_IMPL(Utility, "StreamTrace", "queue t{} cb {:08X} arg {:08X} {} KB in {} chunks, id {}", SDL_GetTicks(), callback, argument, bytes >> 10, count, int32_t(ctx.r3.u32));
}

extern "C" PPC_FUNC(__imp__sub_827DE1C0);
PPC_FUNC(sub_827DE1C0)
{
    if (TraceMode() == 0)
    {
        __imp__sub_827DE1C0(ctx, base);
        return;
    }
    const uint32_t entry = ctx.r3.u32;
    const uint32_t callback = GuestU32(entry + 1548), argument = GuestU32(entry + 1552);
    const uint64_t key = (uint64_t(callback) << 32) | argument;
    const auto started = Clock::now();
    __imp__sub_827DE1C0(ctx, base);
    const auto done = Clock::now();
    std::lock_guard lock(g_lock);
    Flush(SDL_GetTicks() / 1000);
    ++g_second.done;
    ++g_second.callbacks[callback];
    const double read = Ms(done - started);
    g_second.read.Add(read);
    if (auto it = g_pending.find(key); it != g_pending.end())
    {
        const double wait = Ms(started - it->second.queued);
        g_second.wait.Add(wait);
        if (TraceMode() == 2)
            LOGF_IMPL(Utility, "StreamTrace", "read t{} cb {:08X} arg {:08X} {} KB waited {:.1f} ms read {:.2f} ms", SDL_GetTicks(), callback, argument,
                it->second.bytes >> 10, wait, read);
        if (callback == GuestAddress(0x82642308))
        {
            it->second.read = true;
            it->second.done = done;
        }
        else
            g_pending.erase(it);
    }
}

// The main thread making one finished entry usable: r4 = the entry (the callback's argument).
extern "C" PPC_FUNC(__imp__sub_82642F28);
PPC_FUNC(sub_82642F28)
{
    if (TraceMode() == 0)
    {
        __imp__sub_82642F28(ctx, base);
        return;
    }
    const uint32_t entry = ctx.r4.u32;
    __imp__sub_82642F28(ctx, base);
    const auto now = Clock::now();
    std::lock_guard lock(g_lock);
    Flush(SDL_GetTicks() / 1000);
    ++g_second.processed;
    if (auto it = g_pending.find((uint64_t(GuestAddress(0x82642308)) << 32) | entry); it != g_pending.end())
    {
        const double toProcess = it->second.read ? Ms(now - it->second.done) : -1.0;
        const double total = Ms(now - it->second.queued);
        if (toProcess >= 0)
            g_second.toProcess.Add(toProcess);
        g_second.total.Add(total);
        if (TraceMode() == 2)
            LOGF_IMPL(Utility, "StreamTrace", "processed t{} arg {:08X} {} KB read->processed {:.1f} ms total {:.1f} ms", SDL_GetTicks(), entry,
                it->second.bytes >> 10, toProcess, total);
        g_pending.erase(it);
    }
}

// The range test (issue #34). sub_824E1F48 (called through 0x820F8078) walks a list of placed
// entities { entity, next } and requests the model of each whose position (entity +16, or the
// matrix at entity +32, +48) is within entity +80 plus 20 m (f31, the float at 0x82001480) of the
// point at r3 +0/+4/+8. Logged once a second: that focus point against the render camera, and
// entity +80 against the model's distance (model infos 0x82AAD8D0[entity +46], +44): the
// effective request distance.
extern float g_streamTraceCamera[3];

void StreamTraceRangeTest(uint32_t focus, uint32_t head)
{
    if (TraceMode() == 0 || focus < 0x10000 || head < 0x10000)
        return;
    auto f32 = [](uint32_t address) { return std::bit_cast<float>(GuestU32(address)); };
    static std::mutex s_lock;
    static uint64_t s_second = 0;
    static uint32_t s_calls = 0, s_entities = 0, s_inRange = 0;
    static std::vector<float> s_ratios, s_inRangeModelDistance;
    // Entities seen for the first time (they exist once their block's placement file is loaded):
    // their distance to the camera then, against their model's distance. Below 1 means the entity
    // appeared already inside the distance at which its model should be loaded.
    static std::unordered_map<uint32_t, int16_t> s_seen;
    static const std::array<float, 3> s_watch = []
    {
        std::array<float, 3> w{ 0, 0, 0 };
        if (const char* v = Debug::Get("STREAM_WATCH"); v != nullptr)
            sscanf(v, "%f,%f,%f", &w[0], &w[1], &w[2]);
        return w;
    }();
    static std::map<uint32_t, std::string> s_watched;
    static std::vector<float> s_firstSeen, s_firstSeenFar;
    static uint32_t s_new = 0;
    std::lock_guard lock(s_lock);
    ++s_calls;
    uint32_t node = GuestU32(head);
    const float fx = f32(focus), fy = f32(focus + 4), fz = f32(focus + 8);
    for (uint32_t n = 0; node >= 0x10000 && n < 4096; n++)
    {
        const uint32_t entity = GuestU32(node);
        node = GuestU32(node + 4);
        if (entity < 0x10000)
            continue;
        const int16_t model = int16_t(ByteSwap(*reinterpret_cast<const uint16_t*>(g_memory.base + entity + 46)));
        if (model < 0)
            continue;
        const uint32_t info = GuestU32(GuestAddress(0x82AAD8D0) + uint32_t(model) * 4);
        if (info < 0x10000)
            continue;
        const float radius = f32(entity + 80), modelDistance = f32(info + 44);
        ++s_entities;
        if (modelDistance > 1.0f && s_ratios.size() < 100000)
            s_ratios.push_back(radius / modelDistance);
        const uint32_t matrix = GuestU32(entity + 32);
        const uint32_t position = matrix >= 0x10000 ? matrix + 48 : entity + 16;
        const float dx = f32(position) - fx, dy = f32(position + 4) - fy, dz = f32(position + 8) - fz;
        if (auto [it, inserted] = s_seen.try_emplace(entity, model); inserted || it->second != model)
        {
            it->second = model;
            ++s_new;
            if (modelDistance > 1.0f && modelDistance < 300.0f && s_firstSeen.size() < 100000)
                s_firstSeen.push_back(std::sqrt(dx * dx + dy * dy + dz * dz) / modelDistance);
            else if (modelDistance >= 300.0f && s_firstSeenFar.size() < 100000)
                s_firstSeenFar.push_back(std::sqrt(dx * dx + dy * dy + dz * dz) / modelDistance);
        }
        if (dx * dx + dy * dy + dz * dz < (radius + 20.0f) * (radius + 20.0f))
        {
            ++s_inRange;
            if (s_inRangeModelDistance.size() < 100000)
                s_inRangeModelDistance.push_back(modelDistance);
        }
        // RELIBERTY_STREAM_WATCH=<x>,<y>,<radius>: the entities placed near that point, with their
        // LOD parent (entity +76), once a second (issue #63).
        if (s_watch[2] > 0.0f)
        {
            const float wx = f32(position) - s_watch[0], wy = f32(position + 4) - s_watch[1];
            if (wx * wx + wy * wy < s_watch[2] * s_watch[2] && s_watched.size() < 400 && !s_watched.contains(entity))
            {
                const uint32_t parent = GuestU32(entity + 76);
                int16_t parentModel = -2;
                float parentRadius = 0.0f;
                std::string parentSource = "-";
                if (parent >= 0x10000)
                {
                    parentModel = int16_t(ByteSwap(*reinterpret_cast<const uint16_t*>(g_memory.base + parent + 46)));
                    parentRadius = f32(parent + 80);
                    if (parentModel >= 0)
                        parentSource = DrawDistance::ModelSource(GuestU32(GuestAddress(0x82AAD8D0) + uint32_t(parentModel) * 4));
                }
                s_watched[entity] = fmt::format("e 0x{:08X} {} r80 {:g} at {:.1f} {:.1f} {:.1f} focus {:.0f} m | parent 0x{:08X} {} r80 {:g}",
                    entity, DrawDistance::ModelSource(info), radius, f32(position), f32(position + 4), f32(position + 8),
                    std::sqrt(dx * dx + dy * dy + dz * dz), parent, parentSource, parentRadius);
            }
        }
    }
    const uint64_t second = SDL_GetTicks() / 1000;
    if (second == s_second)
        return;
    auto pct = [](std::vector<float>& v, float p) { if (v.empty()) return 0.0f; std::sort(v.begin(), v.end()); return v[size_t(p * (v.size() - 1))]; };
    const float cx = g_streamTraceCamera[0], cy = g_streamTraceCamera[1], cz = g_streamTraceCamera[2];
    const float offset = std::sqrt((cx - fx) * (cx - fx) + (cy - fy) * (cy - fy) + (cz - fz) * (cz - fz));
    const size_t detailed = s_firstSeen.size(), distant = s_firstSeenFar.size();
    LOGF_IMPL(Utility, "StreamTrace", "range t{} calls {} entities {} in range {}: radius / model distance p10 {:.2f} p50 {:.2f} p90 {:.2f}, model distance of in-range p50 {:.0f}; focus {:.1f} {:.1f} {:.1f} (r3 0x{:08X}) camera {:.1f} {:.1f} {:.1f}, {:.1f} m apart; new entities {}: distance / model distance, models < 300 m ({}) p10 {:.2f} p50 {:.2f} p90 {:.2f}, others ({}) p50 {:.2f}",
        second * 1000, s_calls, s_entities, s_inRange, pct(s_ratios, 0.1f), pct(s_ratios, 0.5f), pct(s_ratios, 0.9f), pct(s_inRangeModelDistance, 0.5f),
        fx, fy, fz, focus, cx, cy, cz, offset, s_new, detailed, pct(s_firstSeen, 0.1f), pct(s_firstSeen, 0.5f), pct(s_firstSeen, 0.9f), distant, pct(s_firstSeenFar, 0.5f));
    for (const auto& [entity, text] : s_watched)
        LOGF_IMPL(Utility, "StreamTrace", "watch t{} {}", second * 1000, text);
    s_watched.clear();
    s_new = 0;
    s_firstSeen.clear();
    s_firstSeenFar.clear();
    s_second = second;
    s_calls = s_entities = s_inRange = 0;
    s_ratios.clear();
    s_inRangeModelDistance.clear();
}

// The per-frame processor (returns after its 8 ms budget or when the head entry is not read yet).
extern "C" PPC_FUNC(__imp__sub_826430B0);
PPC_FUNC(sub_826430B0)
{
    if (TraceMode() == 0)
    {
        __imp__sub_826430B0(ctx, base);
        return;
    }
    uint32_t before = 0;
    {
        std::lock_guard lock(g_lock);
        before = g_second.processed;
    }
    const auto start = Clock::now();
    __imp__sub_826430B0(ctx, base);
    const double time = Ms(Clock::now() - start);
    std::lock_guard lock(g_lock);
    Flush(SDL_GetTicks() / 1000);
    ++g_second.frames;
    if (g_second.processed != before)
    {
        ++g_second.framesBusy;
        g_second.frameTime.Add(time);
    }
}

// The detail (LOD) scale (issue #34). The worker sub_82221530(first, last, scene) keeps an entity
// when its distance is within entity +80 (the model's IDE distance) times scene +2340. For the
// main camera, sub_8222AF80 sets scene +2340 = scene +2276 times the float at 0x82A2BDA4 (scene
// = the pointer at 0x82F1CE28), and scene +2336 from +708 of its other argument. Logged once a
// second with RELIBERTY_STREAM_TRACE: those inputs and the scales the worker is called with.
namespace
{
    float GuestF32(uint32_t address)
    {
        return std::bit_cast<float>(GuestU32(address));
    }
}

extern "C" PPC_FUNC(__imp__sub_8222AF80);
PPC_FUNC(sub_8222AF80)
{
    __imp__sub_8222AF80(ctx, base);
    if (TraceMode() == 0)
        return;
    static uint64_t s_second = 0;
    const uint64_t second = SDL_GetTicks() / 1000;
    if (second == s_second)
        return;
    s_second = second;
    const uint32_t scene = GuestU32(GuestAddress(0x82F1CE28));
    if (scene < 0x10000)
        return;
    LOGF_IMPL(Utility, "StreamTrace", "lod t{} scene 0x{:08X}: +2276 {:.4f} x global 0x82A2BDA4 {:.4f} = +2340 {:.4f}, +2336 {:.4f}",
        second * 1000, scene, GuestF32(scene + 2276), GuestF32(GuestAddress(0x82A2BDA4)), GuestF32(scene + 2340), GuestF32(scene + 2336));
}

extern "C" PPC_FUNC(__imp__sub_82221530);
PPC_FUNC(sub_82221530)
{
    if (TraceMode() != 0)
    {
        static std::mutex s_lock;
        static uint64_t s_second = 0;
        static std::map<uint32_t, std::pair<float, uint32_t>> s_scenes;
        const uint32_t scene = ctx.r5.u32;
        std::lock_guard lock(s_lock);
        if (scene >= 0x10000)
        {
            auto& s = s_scenes[scene];
            s.first = GuestF32(scene + 2340);
            ++s.second;
        }
        const uint64_t second = SDL_GetTicks() / 1000;
        if (second != s_second)
        {
            std::string text;
            for (const auto& [address, s] : s_scenes)
                text += fmt::format(" 0x{:08X}: scale {:.4f} x{}", address, s.first, s.second);
            LOGF_IMPL(Utility, "StreamTrace", "lod worker t{}{}", second * 1000, text);
            s_second = second;
            s_scenes.clear();
        }
    }
    __imp__sub_82221530(ctx, base);
}
