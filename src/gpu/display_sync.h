#pragma once

#include <cstdint>
#include <functional>

// Ties the game's frame pacing to the display. The game presents on the emulated vblank, which
// used to be a free-running 60.000 Hz timer; on a 59.94 / 119.88 / 144 Hz display its frames
// slid against the refreshes and every few seconds some stayed on screen one refresh shorter
// or longer (stutter at a steady 60 fps). Here the vblank runs at a whole number of refreshes
// (59.94 Hz on a 119.88 Hz display), its phase is locked to the refreshes measured through
// present wait, and each present is released at the same point of the refresh cycle, so every
// frame stays up for the same number of refreshes. Without present wait (AMD's Windows driver)
// the refreshes come from the OS's vblank events instead (StartVblankEvents).
//
// Modes (live file `display_sync`: off | rate | full, default full):
//   off   the old 60.000 Hz vblank, presents go out at once
//   rate  vblank at a whole number of refreshes, phase and presents free
//   full  rate + vblank phase locked to the refreshes + presents released at a fixed phase
namespace DisplaySync
{
    // The display's refresh rate (from the window's display mode); 0 = unknown.
    void SetRefreshRate(double hz, const char* source);

    // Vblank thread: the time of the next vblank after `previous` (steady_clock nanoseconds).
    int64_t NextVblank(int64_t previous);

    // Present thread, around each swap chain present. BeforePresent once the GPU has finished
    // the frame, at `ready` (steady_clock ns; earlier than now when the frame was done while the
    // previous one was held); it calls `poll` every 250 us or so while it holds the frame.
    // `poll(id)` reports whether present `id` has reached the screen (1), not yet (0), or never
    // will (-1); it must not block.
    void BeforePresent(bool vsync, int64_t ready, const std::function<void()>& poll);
    void AfterPresent(uint64_t presentId, std::function<int(uint64_t)> poll);
    // The swap chain was recreated: pending present ids are dropped.
    void Reset();

    // Windows, for a swap chain without present wait: take the refresh phase and rate from the
    // vblank events of `window`'s display (D3DKMTWaitForVerticalBlankEvent). True when they
    // run; then presents go through BeforePresent as with present wait, but not AfterPresent.
    // Elsewhere always false.
    bool StartVblankEvents(void* window);

    // Sleeps until `ns` (steady_clock); on Windows with a high resolution timer (~0.1 ms instead
    // of the 1 ms tick).
    void WaitUntil(int64_t ns);

    // Dev builds, live file frame_timeline: one "[Timeline] <ms> <event> <value>" line per pacing
    // event (vblank, the game's VdSwap, the CP's present, render submit, GPU done, release, the
    // game's GPU waits), to see where a frame's time goes. Off: one relaxed load per event.
    void SetTimeline(bool enabled);
    bool TimelineEnabled();
    void Timeline(const char* event, int64_t value = 0);
}
