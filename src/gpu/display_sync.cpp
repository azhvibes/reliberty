#include <stdafx.h>
#include "display_sync.h"

#include <debugging/debug_options.h>
#include <os/logger.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace DisplaySync
{
namespace
{
    enum class Mode { Off, Rate, Full };
    constexpr const char* kModeNames[] = { "off", "rate", "full" };

    constexpr int64_t kMs = 1'000'000;
    constexpr int64_t kGameFrame = 1'000'000'000 / 60;
    // Presents are released this long after a refresh (as present wait sees it), so they reach
    // the compositor early in the refresh before the one they are meant for. The vblank comes
    // just after the release: the game has a whole frame until the next release.
    constexpr int64_t kReleaseOffset = 1 * kMs;
    constexpr int64_t kVblankOffset = kReleaseOffset + kMs / 2;

    std::atomic<Mode> g_mode{ Mode::Full };
    std::atomic<int64_t> g_refresh{ 0 };  // ns per refresh, 0 = unknown

    // A refresh time (steady_clock ns, modulo the refresh) as present wait reports it.
    std::atomic<int64_t> g_phase{ 0 };
    std::atomic<bool> g_phaseKnown{ false };

    std::atomic<int64_t> g_vblankDelay{ 0 };  // for the next vblank, from the present thread

    struct Pending
    {
        uint64_t id;
        int64_t presented;
    };

    // Refresh times come from vblank events of the OS (Windows without present wait) instead of
    // the shown times of presents.
    std::atomic<bool> g_vblankEvents{ false };

    std::mutex g_mutex;  // everything below
    std::deque<Pending> g_pending;
    std::function<int(uint64_t)> g_poll;
    bool g_watcherStarted = false;
    int64_t g_lastShown = 0;
    int64_t g_lastSample = 0;  // the previous refresh time fed to the phase
    uint32_t g_samples = 0;
    // The refresh measured from the shown times: refreshes counted since g_measureStart.
    int64_t g_measureStart = 0;
    int64_t g_measureRefreshes = 0;
    int64_t g_measureLogged = 0;
    // Samples in a row further than kPhaseOutlier from the phase, on the same side.
    int32_t g_outliers = 0;
    uint32_t g_shown[5]{};  // frames by refreshes on screen: 0 (replaced), 1, 2, 3, 4+
    int64_t g_holdNs = 0;
    uint32_t g_holds = 0;

    // Present thread only.
    int64_t g_lastRelease = 0;
    int64_t g_minSlack = INT64_MAX;  // since g_slackStart
    int64_t g_slackStart = 0;
    uint32_t g_late = 0;
    uint32_t g_vblankDelays = 0;

    int64_t Now()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    int64_t Mod(int64_t value, int64_t m)
    {
        value %= m;
        return value < 0 ? value + m : value;
    }

    // Signed distance in (-m/2, m/2].
    int64_t Wrap(int64_t value, int64_t m)
    {
        value = Mod(value, m);
        return value > m / 2 ? value - m : value;
    }

    // Vblank period: the whole number of refreshes closest to 1/60 s, or 0 when the display is
    // not within 1% of a multiple of 60 Hz (144 Hz: 60 fps cannot be even there, keep 60.000).
    int64_t FramePeriod(int64_t refresh)
    {
        if (refresh <= 0)
            return 0;
        const int64_t n = std::llround(double(kGameFrame) / double(refresh));
        if (n < 1 || std::abs(n * refresh - kGameFrame) > kGameFrame / 100)
            return 0;
        return n * refresh;
    }

    void SleepUntil(int64_t ns)
    {
#ifdef _WIN32
        // Sleep() and the standard library's sleeps wake on the 1 ms timer tick at best (often a
        // tick later); a high resolution waitable timer wakes within ~0.1 ms.
        thread_local HANDLE s_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const int64_t left = ns - Now();
        if (left <= 0)
            return;
        LARGE_INTEGER due;
        due.QuadPart = -std::max<int64_t>(left / 100, 1);  // relative, in 100 ns units
        if (s_timer != nullptr && SetWaitableTimer(s_timer, &due, 0, nullptr, nullptr, FALSE))
        {
            WaitForSingleObject(s_timer, INFINITE);
            return;
        }
#endif
        std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::nanoseconds(ns)));
    }

    // Calls `poll` about every 250 us until `ns`.
    void SleepUntil(int64_t ns, const std::function<void()>& poll)
    {
        while (true)
        {
            poll();
            const int64_t left = ns - Now();
            if (left <= 0)
                break;
            SleepUntil(Now() + std::min(left, kMs / 4));
        }
    }

    // A refresh at `t`, from a shown present or a vblank event (g_mutex held): measures the
    // refresh rate and follows the phase.
    void OnRefreshSample(int64_t t)
    {
        const int64_t refresh = g_refresh.load();
        if (refresh == 0)
            return;

        if (g_lastSample != 0)
        {
            const int64_t delta = t - g_lastSample;
            const int64_t refreshes = std::llround(double(delta) / double(refresh));

            // The display mode can be off (gamescope's X11 mode says 119.976 Hz on a 120 Hz
            // output): measure it over a growing window of refreshes and use that.
            if (refreshes >= 1 && refreshes <= 8 && std::abs(delta - refreshes * refresh) < refresh / 4)
            {
                g_measureRefreshes += refreshes;
                if (g_measureRefreshes >= 1200)
                {
                    const int64_t measured = (t - g_measureStart) / g_measureRefreshes;
                    if (std::abs(measured - refresh) > refresh / 20000)
                        g_refresh = measured;
                    if (std::abs(measured - g_measureLogged) > refresh / 10000)
                    {
                        g_measureLogged = measured;
                        LOGF_IMPL(Utility, "DisplaySync", "refresh measured {:.3f} Hz over {} refreshes", 1e9 / double(measured), g_measureRefreshes);
                    }
                }
            }
            else
            {
                g_measureStart = t;
                g_measureRefreshes = 0;
            }
        }
        else
        {
            g_measureStart = t;
            g_measureRefreshes = 0;
        }
        g_lastSample = t;

        // The reports jitter: under gamescope they are its composite times, spread over ~3 ms and
        // shifting as it adapts its timing. Releases go out ~7 ms before the next composite, so
        // a phase off by a few ms is harmless while moving it costs frames: after a quick first
        // lock, follow slowly, ignore samples further than kPhaseOutlier and lock again only
        // after half a second of them on the same side.
        constexpr int64_t kPhaseOutlier = 5 * kMs / 2;
        const int64_t sample = Mod(t, refresh);
        const int64_t error = Wrap(sample - g_phase.load(), refresh);
        if (g_samples == 0)
        {
            g_phase = sample;
        }
        else if (g_samples < 30)
        {
            g_phase = Mod(g_phase.load() + error / 4, refresh);
        }
        else if (std::abs(error) <= kPhaseOutlier)
        {
            g_phase = Mod(g_phase.load() + error / 64, refresh);
            g_outliers = 0;
        }
        else
        {
            g_outliers = (g_outliers > 0) == (error > 0) ? g_outliers + (error > 0 ? 1 : -1) : (error > 0 ? 1 : -1);
            if (std::abs(g_outliers) >= 30)
            {
                g_phase = sample;
                g_outliers = 0;
                LOGF_IMPL(Utility, "DisplaySync", "phase moved by {:.2f} ms", error / 1e6);
            }
        }
        if (++g_samples >= 30)
            g_phaseKnown = true;
    }

    // A present reached the screen at `t` (watcher thread, g_mutex held).
    void OnShown(int64_t t)
    {
        const int64_t refresh = g_refresh.load();
        if (refresh == 0)
            return;

        if (g_lastShown != 0)
            g_shown[std::clamp<int64_t>(std::llround(double(t - g_lastShown) / double(refresh)), 0, 4)]++;
        g_lastShown = t;

        static const bool s_log = Debug::Get("DISPLAY_SYNC_LOG") != nullptr;
        if (s_log)
            LOGF_IMPL(Utility, "DisplaySync", "shown at {:.3f} ms of the refresh, phase {:.3f}", Mod(t, refresh) / 1e6, g_phase.load() / 1e6);

        if (!g_vblankEvents)
            OnRefreshSample(t);
    }

    void ReadMode()
    {
        if (!Debug::LiveExists("display_sync"))
            return;

        std::ifstream file(Debug::Live("display_sync"));
        std::string word;
        if (!(file >> word))
            return;

        for (int i = 0; i < 3; i++)
        {
            if (word == kModeNames[i] && g_mode.exchange(Mode(i)) != Mode(i))
                LOGF_IMPL(Utility, "DisplaySync", "mode {}", word);
        }
    }

    void LogStats()
    {
        std::lock_guard lock(g_mutex);
        const int64_t refresh = g_refresh.load();
        const int64_t period = FramePeriod(refresh);
        LOGF_IMPL(Utility, "DisplaySync", "mode {} refresh {:.3f} Hz, vblank {:.3f} ms, phase {}{} | {} for 0/1/2/3/4+ refreshes: {} {} {} {} {} | hold {:.2f} ms avg over {}, {} late, {} vblanks delayed",
            kModeNames[int(g_mode.load())], refresh ? 1e9 / double(refresh) : 0.0, (period ? period : kGameFrame) / 1e6,
            g_phaseKnown ? fmt::format("{:.2f} ms", g_phase.load() / 1e6) : std::string("unknown"), g_vblankEvents ? " (vblank events)" : "",
            g_vblankEvents ? "released" : "shown", g_shown[0], g_shown[1], g_shown[2], g_shown[3], g_shown[4], g_holds ? g_holdNs / 1e6 / g_holds : 0.0, g_holds, g_late, g_vblankDelays);
        g_late = 0;
        g_vblankDelays = 0;
        std::fill(std::begin(g_shown), std::end(g_shown), 0u);
        g_holdNs = 0;
        g_holds = 0;
    }

    void WatcherThread();

    // g_mutex held.
    void StartWatcher()
    {
        if (!g_watcherStarted)
        {
            g_watcherStarted = true;
            std::thread(WatcherThread).detach();
        }
    }

    void WatcherThread()
    {
        int64_t nextMode = 0, nextLog = Now() + 5'000 * kMs;
        while (true)
        {
            const int64_t now = Now();
            if (now >= nextMode)
            {
                ReadMode();
                nextMode = now + 1'000 * kMs;
            }
            if (now >= nextLog)
            {
                LogStats();
                nextLog = now + 5'000 * kMs;
            }

            Pending pending;
            std::function<int(uint64_t)> poll;
            {
                std::lock_guard lock(g_mutex);
                if (!g_pending.empty())
                {
                    pending = g_pending.front();
                    poll = g_poll;
                }
            }
            if (!poll)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }

            const int result = poll(pending.id);
            const int64_t t = Now();
            if (result == 0 && t - pending.presented < 250 * kMs)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                continue;
            }

            std::lock_guard lock(g_mutex);
            if (!g_pending.empty() && g_pending.front().id == pending.id)
                g_pending.pop_front();
            if (result > 0)
                OnShown(t);
        }
    }

#ifdef _WIN32
    // Vblank events from the display driver (gdi32's D3DKMT calls, declared here as in
    // d3dkmthk.h). The thread waits for each vblank of the window's display and feeds its time.
    namespace Kmt
    {
        struct OpenAdapterFromGdiDisplayName { WCHAR deviceName[32]; UINT adapter; LUID adapterLuid; UINT vidPnSourceId; };
        struct WaitForVerticalBlankEvent { UINT adapter; UINT device; UINT vidPnSourceId; };
        struct CloseAdapter { UINT adapter; };

        LONG(APIENTRY* g_open)(OpenAdapterFromGdiDisplayName*);
        LONG(APIENTRY* g_wait)(const WaitForVerticalBlankEvent*);
        LONG(APIENTRY* g_close)(const CloseAdapter*);
    }

    struct VblankAdapter
    {
        HMONITOR monitor = nullptr;
        Kmt::OpenAdapterFromGdiDisplayName open{};
    };

    // The adapter showing `window` (its display's vidpn source); false when it cannot be opened.
    bool OpenVblankAdapter(HWND window, VblankAdapter& adapter)
    {
        const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (monitor == nullptr || !GetMonitorInfoW(monitor, &info))
            return false;

        VblankAdapter opened;
        opened.monitor = monitor;
        static_assert(sizeof(opened.open.deviceName) == sizeof(info.szDevice));
        memcpy(opened.open.deviceName, info.szDevice, sizeof(info.szDevice));
        const LONG status = Kmt::g_open(&opened.open);

        std::string name;
        for (const WCHAR* c = info.szDevice; *c != 0; c++)
            name += char(*c < 0x80 ? *c : '?');
        if (status != 0)
        {
            LOGF_IMPL(Utility, "DisplaySync", "no vblank events for {}: D3DKMTOpenAdapterFromGdiDisplayName failed (0x{:08X})", name, uint32_t(status));
            return false;
        }
        LOGF_IMPL(Utility, "DisplaySync", "vblank events from {} (vidpn source {})", name, opened.open.vidPnSourceId);
        adapter = opened;
        return true;
    }

    void CloseVblankAdapter(VblankAdapter& adapter)
    {
        if (adapter.monitor != nullptr)
        {
            const Kmt::CloseAdapter close{ adapter.open.adapter };
            Kmt::g_close(&close);
            adapter.monitor = nullptr;
        }
    }

    void OnVblank(int64_t t)
    {
        std::lock_guard lock(g_mutex);
        OnRefreshSample(t);
    }

    void VblankEventThread(HWND window, VblankAdapter adapter)
    {
        // Woken by the vblank interrupt: the sooner it runs, the closer its time to the vblank.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

        int64_t nextCheck = Now() + 1'000 * kMs;
        uint32_t failures = 0;
        while (true)
        {
            // Follow the window to another display.
            const int64_t now = Now();
            if (now >= nextCheck || adapter.monitor == nullptr)
            {
                nextCheck = now + 1'000 * kMs;
                if (adapter.monitor != MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST))
                {
                    CloseVblankAdapter(adapter);
                    if (!OpenVblankAdapter(window, adapter))
                    {
                        std::this_thread::sleep_for(std::chrono::seconds(1));
                        continue;
                    }
                    std::lock_guard lock(g_mutex);
                    g_lastSample = 0;
                }
            }

            const Kmt::WaitForVerticalBlankEvent wait{ adapter.open.adapter, 0, adapter.open.vidPnSourceId };
            const LONG status = Kmt::g_wait(&wait);
            const int64_t t = Now();
            if (status != 0)
            {
                // Display off, mode change or adapter lost: reopen in a while.
                if (failures++ < 5)
                    LOGF_IMPL(Utility, "DisplaySync", "D3DKMTWaitForVerticalBlankEvent failed (0x{:08X})", uint32_t(status));
                CloseVblankAdapter(adapter);
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            OnVblank(t);
        }
    }
#endif
}

void SetRefreshRate(double hz, const char* source)
{
    const int64_t refresh = hz > 0 ? std::llround(1e9 / hz) : 0;
    if (g_refresh.exchange(refresh) != refresh)
    {
        g_phaseKnown = false;
        std::lock_guard lock(g_mutex);
        g_samples = 0;
        g_lastShown = 0;
        g_lastSample = 0;
        LOGF_IMPL(Utility, "DisplaySync", "refresh {:.3f} Hz ({}), vblank {}", hz, source,
            FramePeriod(refresh) ? fmt::format("{:.3f} ms", FramePeriod(refresh) / 1e6) : std::string("60.000 Hz (not a multiple of 60)"));
    }
}

int64_t NextVblank(int64_t previous)
{
    const int64_t now = Now();
    const int64_t refresh = g_refresh.load();
    const int64_t period = g_mode != Mode::Off ? FramePeriod(refresh) : 0;
    const int64_t delay = g_vblankDelay.exchange(0);
    if (period == 0)
        return std::max(previous + kGameFrame, now - kGameFrame);

    int64_t next = std::max(previous + period + std::min(delay, period), now - period);
    if (g_mode == Mode::Full && g_phaseKnown)
        next += std::clamp(Wrap(g_phase.load() + kVblankOffset - next, refresh) / 8, -kMs / 4, kMs / 4);
    return next;
}

void BeforePresent(bool vsync, int64_t ready, const std::function<void()>& poll)
{
    const int64_t refresh = g_refresh.load();
    const int64_t period = FramePeriod(refresh);
    if (g_mode != Mode::Full || !vsync || period == 0 || !g_phaseKnown)
    {
        g_lastRelease = 0;
        return;
    }

    // Called once the GPU has finished the frame (at `ready`). Release points are a refresh +
    // kReleaseOffset. Each frame goes out a whole frame after the previous one; a frame the GPU
    // finishes too late takes the next release point and the cadence continues from there (one
    // refresh more latency, a single long frame instead of a long and a short one). After 10 s
    // with more than a refresh to spare on every frame, the next vblank comes a refresh later:
    // the game makes its frames a refresh later from then on, a refresh less latency (again a
    // single long frame). Releasing a refresh earlier instead would only queue the frame behind
    // the previous one at 60 Hz, where a frame is one refresh.
    const int64_t now = Now();
    const auto align = [&](int64_t t) { return t + Mod(g_phase.load() + kReleaseOffset - t, refresh); };
    int64_t release = align(now);
    bool late = false;
    uint32_t delayed = 0;
    if (g_lastRelease != 0 && now - g_lastRelease < 4 * period)
    {
        const int64_t target = align(g_lastRelease + period - refresh / 2);
        if (now <= target)
        {
            release = target;
            g_minSlack = std::min(g_minSlack, target - std::min(ready, now));
            if (now - g_slackStart > 10'000 * kMs)
            {
                if (g_minSlack > refresh + kMs)
                {
                    g_vblankDelay += refresh;
                    delayed = 1;
                }
                g_minSlack = INT64_MAX;
                g_slackStart = now;
            }
        }
        else
        {
            late = true;
            g_minSlack = INT64_MAX;
            g_slackStart = now;
        }
    }
    SleepUntil(release, poll);
    // With vblank events there are no shown times: count the refreshes between releases instead.
    const int64_t lastRelease = g_lastRelease;
    g_lastRelease = release;

    std::lock_guard lock(g_mutex);
    if (g_vblankEvents && lastRelease != 0)
        g_shown[std::clamp<int64_t>(std::llround(double(release - lastRelease) / double(refresh)), 0, 4)]++;
    g_holdNs += release - now;
    g_holds++;
    g_late += late;
    g_vblankDelays += delayed;
}

void AfterPresent(uint64_t presentId, std::function<int(uint64_t)> poll)
{
    std::lock_guard lock(g_mutex);
    g_poll = std::move(poll);
    g_pending.push_back({ presentId, Now() });
    if (g_pending.size() > 16)
        g_pending.pop_front();
    StartWatcher();
}

void Reset()
{
    std::lock_guard lock(g_mutex);
    g_pending.clear();
    g_lastShown = 0;
    g_lastSample = 0;
}

bool StartVblankEvents(void* window)
{
#ifdef _WIN32
    const HMODULE gdi = GetModuleHandleW(L"gdi32.dll") ? GetModuleHandleW(L"gdi32.dll") : LoadLibraryW(L"gdi32.dll");
    if (gdi == nullptr)
        return false;
    Kmt::g_open = reinterpret_cast<decltype(Kmt::g_open)>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName"));
    Kmt::g_wait = reinterpret_cast<decltype(Kmt::g_wait)>(GetProcAddress(gdi, "D3DKMTWaitForVerticalBlankEvent"));
    Kmt::g_close = reinterpret_cast<decltype(Kmt::g_close)>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
    if (Kmt::g_open == nullptr || Kmt::g_wait == nullptr || Kmt::g_close == nullptr)
    {
        LOG_IMPL(Utility, "DisplaySync", "no vblank events: gdi32 lacks the D3DKMT calls");
        return false;
    }

    VblankAdapter adapter;
    if (!OpenVblankAdapter(HWND(window), adapter))
        return false;

    g_vblankEvents = true;
    std::thread(VblankEventThread, HWND(window), adapter).detach();
    std::lock_guard lock(g_mutex);
    StartWatcher();
    return true;
#else
    (void)window;
    return false;
#endif
}

void WaitUntil(int64_t ns)
{
    SleepUntil(ns);
}

namespace
{
    std::atomic<bool> g_timeline{ false };
}

void SetTimeline(bool enabled)
{
    if (g_timeline.exchange(enabled) != enabled)
        LOGF_IMPL(Utility, "DisplaySync", "frame timeline {}", enabled ? "on" : "off");
}

bool TimelineEnabled()
{
    return g_timeline.load(std::memory_order_relaxed);
}

void Timeline(const char* event, int64_t value)
{
    if (TimelineEnabled())
        LOGF_IMPL(Utility, "Timeline", "{:.3f} {} {}", double(Now()) / 1e6, event, value);
}
}
