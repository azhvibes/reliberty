// 1:1 camera look (mouse, gyro; issue #26). The game turns the camera only through the look
// stick: an 8-bit axis, a 0.25 deadzone, a curve, then a heading/pitch velocity that is smoothed
// towards the stick's target rate and capped. None of that can give a 1:1 turn, so the hooks add
// the look delta (hid::TakeLookDelta, radians) straight to the camera's angles after the game's
// own update. The stick keeps working: both add up.
//
// CCamFollowPed (on foot), update sub_824F7F40, camera in r31: pitch +772 (clamped to f19..f24),
// heading +776 (wrapped to +-pi), heading/pitch velocity +780/+784. At 0x824F8928 both angles are
// final for the frame; the view direction is built from them right after. f31 is the desired
// pitch the camera keeps for the next frame.
//
// CCamAimWeapon (aiming), look input in sub_82501D88, camera in r31: pitch +504, heading +508, their
// velocities +512 / +516, smoothed with an acceleration ramp (+520). At 0x82502158 both angles are
// final; when locked on a target (r28) the camera aims at it instead and the look delta is left out.
//
// CCamFpsWeapon (sniper scope / first-person aim), update sub_824F8D60, camera in r31: pitch +324,
// heading +328, velocities +332 / +336; r26 points at the limits (pitch max +8 / min +12, heading max +16 / min +20).
// At 0x824F92E8 both are final; the heading is applied to the ped right after. The field of view
// is at +96 (degrees): the scope opens at r26 +24 (45, zoomed out), the zoom input multiplies or
// divides it down to +28 (5; +32, 7.5, when sub_826745D8), and the stick's turn rate is scaled by
// it. The look delta is scaled by tan(fov / 2) against the widest field of view, so a mouse count
// or a gyro degree moves the same distance on screen at every zoom.
//
// The heading also chases the ped: each frame the camera aims at the heading from its last
// position to the ped (adjusted by sub_824F41E8, which swings it behind a moving ped), as the
// rate f29 = (desired - heading) / dt (0x824F857C), on top of the stick's rate. While the ped
// walks this pulls a 1:1 turn back almost completely within a second, so for kFollowHold after the
// last look input f29 is zero: the camera orbits the ped at the heading it was given, as in PC
// games. The stick keeps the game's behaviour.

#include <stdafx.h>
#include <cpu/ppc_context.h>
#include <kernel/memory.h>
#include <hid/hid.h>
#include <user/config.h>
#include <os/logger.h>
#include <debugging/debug_options.h>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <mutex>
#include <numbers>
#include <optional>

namespace
{
    float LoadFloat(uint32_t address)
    {
        return std::bit_cast<float>(ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.base + address)));
    }

    void StoreFloat(uint32_t address, float value)
    {
        *reinterpret_cast<uint32_t*>(g_memory.base + address) = ByteSwap(std::bit_cast<uint32_t>(value));
    }

    float WrapAngle(float angle)
    {
        constexpr float pi = std::numbers::pi_v<float>;
        if (angle > pi)
            angle -= 2.0f * pi;
        else if (angle < -pi)
            angle += 2.0f * pi;
        return angle;
    }

    constexpr auto kFollowHold = std::chrono::seconds(2);
    std::chrono::steady_clock::time_point g_lastLook;
    std::atomic<int64_t> g_lastCameraUpdateNs{ 0 };

    int64_t NowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // RELIBERTY_CAMERA_LOOK_LOG: log the angles of every camera update that took a delta.
    bool LogEnabled()
    {
        static const bool enabled = Debug::Get("CAMERA_LOOK_LOG") != nullptr;
        return enabled;
    }
}

namespace
{
    // Cheats menu bookmarks (gta4_cheats.cpp): the follow camera's angles, read and set.
    std::atomic<float> g_followHeading{ 0.0f }, g_followPitch{ 0.0f };
    std::atomic<int64_t> g_lastFollowUpdateNs{ 0 };
    std::mutex g_setMutex;
    std::optional<std::pair<float, float>> g_setAngles;
    std::chrono::steady_clock::time_point g_setUntil;

    // A teleport puts the camera behind the ped over the next frames, so the angles are held for
    // kSetFor; kFollowHold after that keeps the ped from pulling the heading back.
    constexpr auto kSetFor = std::chrono::milliseconds(750);

    bool ApplyFollowAngles(uint32_t camera, PPCRegister& f19, PPCRegister& f24, PPCRegister& f31)
    {
        std::lock_guard lock(g_setMutex);
        if (!g_setAngles)
            return false;
        const auto now = std::chrono::steady_clock::now();
        if (now > g_setUntil)
        {
            g_setAngles.reset();
            return false;
        }
        const float pitch = std::clamp(g_setAngles->second, float(f24.f64), float(f19.f64));
        StoreFloat(camera + 776, WrapAngle(g_setAngles->first));
        StoreFloat(camera + 772, pitch);
        f31.f64 = pitch;
        g_followHeading = WrapAngle(g_setAngles->first);
        g_followPitch = pitch;
        g_lastFollowUpdateNs = NowNs();
        g_lastLook = now;
        return true;
    }
}

bool GTA4_FollowCameraAngles(float& heading, float& pitch)
{
    heading = g_followHeading;
    pitch = g_followPitch;
    return NowNs() - g_lastFollowUpdateNs.load() < 200'000'000;
}

void GTA4_SetFollowCameraAngles(float heading, float pitch)
{
    std::lock_guard lock(g_setMutex);
    g_setAngles = { heading, pitch };
    g_setUntil = std::chrono::steady_clock::now() + kSetFor;
}

extern std::atomic<bool> g_gameplayShown; // kernel/xam.cpp

void GTA4_FollowPedLook(PPCRegister& r31, PPCRegister& f19, PPCRegister& f24, PPCRegister& f31)
{
    g_lastCameraUpdateNs = NowNs();
    g_gameplayShown.store(true, std::memory_order_relaxed);

    float yaw, pitch;
    const bool took = hid::TakeLookDelta(yaw, pitch);
    if (LogEnabled())
    {
        // Every update, with or without a delta, and the time since the last one (pacing).
        static int64_t s_frameNs = 0;
        const int64_t nowNs = NowNs();
        LOGF_IMPL(Utility, "CameraLook", "pace d={:.6f} frame={:.3f}", took ? yaw : 0.0f, (nowNs - s_frameNs) * 1e-6);
        s_frameNs = nowNs;
    }
    const uint32_t camera = r31.u32;
    if (ApplyFollowAngles(camera, f19, f24, f31))
        return;
    g_followHeading = LoadFloat(camera + 776);
    g_followPitch = LoadFloat(camera + 772);
    g_lastFollowUpdateNs = NowNs();
    if (!took)
        return;

    g_lastLook = std::chrono::steady_clock::now();

    // Turning right lowers the heading (the stick's X is negated in sub_824F13E0).
    const float heading = WrapAngle(LoadFloat(camera + 776) - yaw);
    const float pitchAngle = std::clamp(LoadFloat(camera + 772) + pitch, float(f24.f64), float(f19.f64));
    StoreFloat(camera + 776, heading);
    StoreFloat(camera + 772, pitchAngle);
    // f31 is the desired pitch the camera keeps for the next frame (its direction at +64 is built
    // from it right after this point); without it the pitch is pulled back to where it was.
    f31.f64 = std::clamp(float(f31.f64) + pitch, float(f24.f64), float(f19.f64));

    if (LogEnabled())
        LOGF_IMPL(Utility, "CameraLook", "follow-ped cam=0x{:08X} heading={:.6f} pitch={:.6f} (d {:.6f} {:.6f}, pitch {:.3f}..{:.3f}) vel={:.5f}",
            camera, heading, pitchAngle, yaw, pitch, f24.f64, f19.f64, LoadFloat(camera + 780));
}

namespace
{
    // An aiming camera's angles as the hook left them, to tell the game's own turn this frame
    // (from the stick) for GyroStickSpeed.
    struct AimTrack
    {
        uint32_t camera = 0;
        float heading = 0.0f, pitch = 0.0f;
        int64_t ns = 0;

        // The extra turn that makes the game's own turn since the last update GyroStickSpeed times
        // as fast, while gyro aim is on. Not on an aim's first update (the camera jumps into place).
        void Boost(uint32_t current, float headingNow, float pitchNow, float& extraHeading, float& extraPitch) const
        {
            extraHeading = extraPitch = 0.0f;
            if (!Config::GyroAim || current != camera || NowNs() - ns > 100'000'000)
                return;
            const float speed = std::clamp(float(Config::GyroStickSpeed), 1.0f, 10.0f) - 1.0f;
            extraHeading = WrapAngle(headingNow - heading) * speed;
            extraPitch = (pitchNow - pitch) * speed;
        }

        void Set(uint32_t current, float headingNow, float pitchNow)
        {
            camera = current;
            heading = headingNow;
            pitch = pitchNow;
            ns = NowNs();
        }
    };

    // Mouse and gyro look delta (gyro is taken only by the aiming cameras).
    bool TakeAimDelta(float& yaw, float& pitch)
    {
        float gyroYaw, gyroPitch;
        const bool mouse = hid::TakeLookDelta(yaw, pitch);
        const bool gyro = hid::TakeGyroDelta(gyroYaw, gyroPitch);
        yaw += gyroYaw;
        pitch += gyroPitch;
        return mouse || gyro;
    }
}

void GTA4_AimWeaponLook(PPCRegister& r31, PPCRegister& r28)
{
    g_lastCameraUpdateNs = NowNs();

    static AimTrack s_track;
    float yaw, pitch;
    const bool look = TakeAimDelta(yaw, pitch);
    const uint32_t camera = r31.u32;
    float heading = LoadFloat(camera + 508), pitchAngle = LoadFloat(camera + 504);

    // Locked on, the camera aims at the target: no look delta, no stick boost.
    if ((r28.u32 & 0xFF) == 0)
    {
        float extraHeading, extraPitch;
        s_track.Boost(camera, heading, pitchAngle, extraHeading, extraPitch);
        if (look || extraHeading != 0.0f || extraPitch != 0.0f)
        {
            constexpr float kPitchLimit = 1.45f;
            heading = WrapAngle(heading - yaw + extraHeading);
            pitchAngle = std::clamp(pitchAngle + pitch + extraPitch, -kPitchLimit, kPitchLimit);
            StoreFloat(camera + 508, heading);
            StoreFloat(camera + 504, pitchAngle);

            if (LogEnabled())
                LOGF_IMPL(Utility, "CameraLook", "aim cam=0x{:08X} heading={:.6f} pitch={:.6f} (d {:.6f} {:.6f}, stick extra {:.6f} {:.6f})",
                    camera, heading, pitchAngle, yaw, pitch, extraHeading, extraPitch);
        }
    }
    s_track.Set(camera, heading, pitchAngle);
}

void GTA4_FpsWeaponLook(PPCRegister& r31, PPCRegister& r26)
{
    g_lastCameraUpdateNs = NowNs();

    static AimTrack s_track;
    float yaw, pitch;
    const bool look = TakeAimDelta(yaw, pitch);
    const uint32_t camera = r31.u32, limits = r26.u32;
    float heading = LoadFloat(camera + 328), pitchAngle = LoadFloat(camera + 324);

    // Zoom: tan(fov / 2) against the widest field of view of this camera.
    constexpr float kHalfDegree = std::numbers::pi_v<float> / 360.0f;
    const float fov = LoadFloat(camera + 96);
    const float widest = LoadFloat(limits + 24);
    float zoom = 1.0f;
    if (fov > 0.0f && fov < widest && widest < 180.0f)
        zoom = std::tan(fov * kHalfDegree) / std::tan(widest * kHalfDegree);
    yaw *= zoom;
    pitch *= zoom;

    float extraHeading, extraPitch;
    s_track.Boost(camera, heading, pitchAngle, extraHeading, extraPitch);
    if (look || extraHeading != 0.0f || extraPitch != 0.0f)
    {
        // As the game clamps them: max(min(x, max), min).
        heading = std::max(std::min(WrapAngle(heading - yaw + extraHeading), LoadFloat(limits + 16)), LoadFloat(limits + 20));
        pitchAngle = std::max(std::min(pitchAngle + pitch + extraPitch, LoadFloat(limits + 8)), LoadFloat(limits + 12));
        StoreFloat(camera + 328, heading);
        StoreFloat(camera + 324, pitchAngle);

        if (LogEnabled())
            LOGF_IMPL(Utility, "CameraLook", "fps cam=0x{:08X} heading={:.6f} pitch={:.6f} (d {:.6f} {:.6f}, stick extra {:.6f} {:.6f}, pitch {:.3f}..{:.3f}, heading {:.3f}..{:.3f}, fov {:.3f} of {:.3f}/{:.3f}/{:.3f}, zoom {:.4f})",
                camera, heading, pitchAngle, yaw, pitch, extraHeading, extraPitch,
                LoadFloat(limits + 12), LoadFloat(limits + 8), LoadFloat(limits + 20), LoadFloat(limits + 16),
                fov, LoadFloat(limits + 24), LoadFloat(limits + 28), LoadFloat(limits + 32), zoom);
    }
    s_track.Set(camera, heading, pitchAngle);
}

// sub_824F7F40 after f29 (the heading rate that chases the ped) is computed.
void GTA4_FollowPedHoldHeading(PPCRegister& f29)
{
    if (std::chrono::steady_clock::now() - g_lastLook < kFollowHold)
        f29.f64 = 0.0;
}

// True while a hooked camera takes the look delta (gta4_controls.cpp turns it into look-stick
// deflection otherwise).
bool GTA4_CameraLookActive()
{
    return NowNs() - g_lastCameraUpdateNs.load() < 100'000'000;
}
