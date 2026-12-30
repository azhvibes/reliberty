// Hooks on the XDK's D3D code inside the game.
#include <stdafx.h>
#include <gpu/display_sync.h>
#include <gpu/video.h>
#include <kernel/function.h>
#include <kernel/memory.h>
#include <os/logger.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <unordered_set>

// D3DDevice_CreatePixelShader (sub_829D1758) and D3DDevice_CreateVertexShader (sub_829D1868) both
// take the shader container in r3 and run unchanged. The wrappers check that the shader is in the
// recompiled shader cache and register its microcode copy.
PPC_FUNC_IMPL(__imp__sub_829D1758);
PPC_FUNC(sub_829D1758)
{
    const uint32_t container = ctx.r3.u32;
    Video::CheckGuestShader(base, container, "PS");
    __imp__sub_829D1758(ctx, base);
    Video::RegisterGuestShader(base, container, ctx.r3.u32, 40);
}

PPC_FUNC_IMPL(__imp__sub_829D1868);
PPC_FUNC(sub_829D1868)
{
    const uint32_t container = ctx.r3.u32;
    Video::CheckGuestShader(base, container, "VS");
    __imp__sub_829D1868(ctx, base);
    Video::RegisterGuestShader(base, container, ctx.r3.u32, 872);
}

// Debug (RELIBERTY_XENOS_DEBUG): log the vertex declarations the XDK's vertex fetch patcher
// (sub_829DA138) binds shaders to, once per declaration.
PPC_FUNC_IMPL(__imp__sub_829DA138);
PPC_FUNC(sub_829DA138)
{
    static const bool s_debug = Debug::Get("XENOS_DEBUG") != nullptr;
    if (s_debug)
    {
        static std::mutex s_lock;
        static std::unordered_set<uint32_t> s_seen;
        std::lock_guard lock(s_lock);
        const uint32_t decl = ctx.r5.u32;
        if (decl != 0 && s_seen.size() < 200 && s_seen.insert(decl).second)
        {
            auto* base = static_cast<const uint8_t*>(g_memory.Translate(decl));
            const uint32_t count = ByteSwap(*reinterpret_cast<const uint32_t*>(base + 24));
            std::string text;
            for (uint32_t i = 0; i < count && i < 16; i++)
            {
                const uint8_t* e = base + 52 + i * 12;
                text += fmt::format(" [s{} o{} t{:08X} u{}.{}]", (e[0] << 8) | e[1], (e[2] << 8) | e[3],
                    ByteSwap(*reinterpret_cast<const uint32_t*>(e + 4)), e[9], e[10]);
            }
            LOGF_IMPL(Utility, "Xenos", "vertex fetch patch: decl 0x{:08X} r3 0x{:08X} r4 0x{:08X} r6 0x{:08X} r7 {} elements{}", decl, ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, ctx.r7.u32, text);
        }
    }
    __imp__sub_829DA138(ctx, base);
}

// D3D's GPU wait loops (fence, ring space, frames in flight) call sub_829CFED0 once per check and
// otherwise spin. On the Xbox that is cheap; here it burns a whole core and starves the audio
// mixer, so give the CPU away briefly on every check.
PPC_FUNC_IMPL(__imp__sub_829CFED0);
PPC_FUNC(sub_829CFED0)
{
    if (DisplaySync::TimelineEnabled())
    {
        // Runs of checks from one wait loop (by return address): logged when the next run starts.
        thread_local auto t_start = std::chrono::steady_clock::time_point{}, t_last = t_start;
        thread_local uint32_t t_lr = 0;
        const auto now = std::chrono::steady_clock::now();
        if (uint32_t(ctx.lr) != t_lr || now - t_last > std::chrono::milliseconds(1))
        {
            if (t_lr != 0 && t_last - t_start > std::chrono::microseconds(300))
                LOGF_IMPL(Utility, "Timeline", "{:.3f} gpuwait {:08X} {:.2f} ms",
                    std::chrono::duration<double, std::milli>(t_start.time_since_epoch()).count(), t_lr,
                    std::chrono::duration<double, std::milli>(t_last - t_start).count());
            t_start = now;
            t_lr = uint32_t(ctx.lr);
        }
        t_last = now;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    __imp__sub_829CFED0(ctx, base);
}
