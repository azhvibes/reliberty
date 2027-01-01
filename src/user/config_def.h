// This file gets included in both config.h and config.cpp, with their own macros changing
// the preprocessed output. The header is only going to have the declarations this way.

CONFIG_DEFINE_ENUM_LOCALISED("System", ELanguage, Language, ELanguage::English, true);
CONFIG_DEFINE("System", bool, ShowConsole, false, false);
// SkipIntro: the same as --skip-intro (no legal screen and logos at boot, kernel/io/rpf_overlay.cpp),
// for launchers where passing arguments is awkward.
CONFIG_DEFINE("System", bool, SkipIntro, false, true);
// KeepLogs: how many runs' logs and crash reports are kept (reports/run_log.h), this run's included.
// 0: none is written, -1: all are kept. Read before the other settings (Config::LoadEarly).
CONFIG_DEFINE("System", int32_t, KeepLogs, 10, true);

// The launcher (src/launcher/). LastPlayed: PlayedGame::key, written by the game when it starts.
CONFIG_DEFINE_ENUM("Launcher", EShowLauncher, ShowLauncher, EShowLauncher::SeveralGames, false);
CONFIG_DEFINE("Launcher", std::string, LastPlayed, "", false);

CONFIG_DEFINE_LOCALISED("Input", bool, AllowBackgroundInput, false, false);
// ButtonPrompts: the buttons in the game's texts (patches/gta4_button_prompts.cpp). Auto: those of the
// device used last; the mouse alone does not count, as it may be a pad's gyro.
CONFIG_DEFINE_ENUM("Input", EButtonPrompts, ButtonPrompts, EButtonPrompts::Auto, false);

// Keyboard and mouse (patches/gta4_controls.cpp): mouse look turns the camera 1:1 (sensitivity 0..10,
// 5 = 0.002 rad per count, each 2.5 steps doubles it); the keys and buttons drive the game's actions
// directly, independent of the controller layout chosen in the pause menu.
CONFIG_DEFINE("KeyboardMouse", bool, MouseLook, true, false);
CONFIG_DEFINE("KeyboardMouse", float, MouseSensitivity, 5.0f, false);
CONFIG_DEFINE("KeyboardMouse", bool, InvertMouse, false, false);
CONFIG_DEFINE("KeyboardMouse", std::string, Key_Walk, "Left Alt", false);
// Drive-by aim without firing (the pad's drive-by aims and fires on one button); fire with VehAttack.
CONFIG_DEFINE("KeyboardMouse", std::string, Key_VehAim, "Mouse2", false);
// Bindings whose defaults changed and that were moved to the new ones (Config::Load).
CONFIG_DEFINE("KeyboardMouse", int32_t, BindingsVersion, 0, false);
#define GTA4_ACTION(index, name, kind, binding) CONFIG_DEFINE("KeyboardMouse", std::string, Key_##name, binding, false);
#include <patches/gta4_actions.inl>
#undef GTA4_ACTION

// Native gyro aim (hid/gyro.cpp): opt-in; turns only the aiming cameras (gun aim, sniper scope),
// on top of the stick. Needs the controller's own gyro: DualSense, DualShock 4, Switch Pro, the Steam
// Controller 2026, ... With Steam Input enabled for the game, Steam owns the controller and the game
// only sees a virtual pad without a gyro. Sensitivity 0..10: 5 = 1.5x the controller's rotation, x2
// every 2.5 steps. Space: "Player" (turns around the world's vertical, however the controller is
// held) or "Yaw" (the controller's own yaw axis).
CONFIG_DEFINE("Gyro", bool, GyroAim, false, false);
CONFIG_DEFINE("Gyro", float, GyroSensitivity, 5.0f, false);
CONFIG_DEFINE("Gyro", std::string, GyroSpace, "Player", false);
CONFIG_DEFINE("Gyro", bool, GyroInvertY, false, false);
// While gyro aim is on, the stick turns the aiming cameras this many times as fast (1..10): the gyro
// does the fine aim, the stick the big turns.
CONFIG_DEFINE("Gyro", float, GyroStickSpeed, 3.0f, false);

CONFIG_DEFINE_LOCALISED("Audio", float, MasterVolume, 1.0f, false);
CONFIG_DEFINE_LOCALISED("Audio", float, MusicVolume, 0.6f, false);
CONFIG_DEFINE_LOCALISED("Audio", float, EffectsVolume, 0.6f, false);
CONFIG_DEFINE_ENUM_LOCALISED("Audio", EChannelConfiguration, ChannelConfiguration, EChannelConfiguration::Stereo, true);
CONFIG_DEFINE_LOCALISED("Audio", bool, MuteOnFocusLost, true, false);
CONFIG_DEFINE_LOCALISED("Audio", bool, MusicAttenuation, false, false);

CONFIG_DEFINE("Video", std::string, GraphicsDevice, "", true);
CONFIG_DEFINE_ENUM("Video", EGraphicsAPI, GraphicsAPI, EGraphicsAPI::Auto, true);
CONFIG_DEFINE("Video", int32_t, WindowX, WINDOWPOS_CENTRED, false);
CONFIG_DEFINE("Video", int32_t, WindowY, WINDOWPOS_CENTRED, false);
CONFIG_DEFINE_LOCALISED("Video", int32_t, WindowSize, -1, false);
CONFIG_DEFINE("Video", int32_t, WindowWidth, 1280, false);
CONFIG_DEFINE("Video", int32_t, WindowHeight, 720, false);
CONFIG_DEFINE_ENUM("Video", EWindowState, WindowState, EWindowState::Normal, false);
CONFIG_DEFINE_LOCALISED("Video", int32_t, Monitor, 0, false);
CONFIG_DEFINE_ENUM_LOCALISED("Video", EAspectRatio, AspectRatio, EAspectRatio::Fit, false);
// Smooth (bilinear) scaling of the presented image when it is resized; false: sharp nearest texels.
CONFIG_DEFINE("Video", bool, SmoothScaling, true, false);
CONFIG_DEFINE_LOCALISED("Video", float, ResolutionScale, 1.0f, false);
CONFIG_DEFINE_LOCALISED("Video", bool, Fullscreen, true, false);
CONFIG_DEFINE_LOCALISED("Video", bool, VSync, true, false);
CONFIG_DEFINE_ENUM("Video", ETripleBuffering, TripleBuffering, ETripleBuffering::Auto, false);
CONFIG_DEFINE_LOCALISED("Video", int32_t, FPS, 60, false);
CONFIG_DEFINE("Video", bool, ShowFPS, false, false);
CONFIG_DEFINE("Video", uint32_t, MaxFrameLatency, 2, false);
CONFIG_DEFINE_LOCALISED("Video", float, Brightness, 0.5f, false);
CONFIG_DEFINE("Video", uint32_t, AnisotropicFiltering, 16, false);

// reliberty's own settings.
// ExposureScale: extra tone-mapping exposure divisor; 1 = as the game renders (matches Xenia and
// the 360). It used to default to 2 to hide the missing RB_COLOR_INFO exponent bias (fixed).
CONFIG_DEFINE("Graphics", float, ExposureScale, 1.0f, false);
// DisplayGammaRamp: apply the gamma ramp the game programs into the 360's display output (as on the
// console); false uses a fixed curve. DisplayGammaType: what the game is told the TV is,
// 1 = sRGB, 2 = BT.709 (HDTV, like Xenia), 3 = power 2.22.
CONFIG_DEFINE("Graphics", bool, DisplayGammaRamp, true, false);
CONFIG_DEFINE("Graphics", int32_t, DisplayGammaType, 2, true);
// EdgeAntiAliasing: GTA IV's own edge blend in the final composite, fed with edges found in the
// scene depth (the console finds them by comparing the two samples of its 2x MSAA G-buffer).
CONFIG_DEFINE("Graphics", bool, EdgeAntiAliasing, true, false);
// TemporalAA: accumulate the final composite over frames, with the camera projection jittered by
// a sub-pixel offset per frame (host side). Calms sub-pixel geometry, specular and alpha-tested
// shimmer while moving; the history is clamped to the current frame's neighbourhood, so moving
// objects ghost only briefly (camera reprojection only, no per-object motion vectors).
CONFIG_DEFINE("Graphics", bool, TemporalAA, false, false);
// ShadowFiltering: sun shadows compare the four shadow map texels around each of the game's taps
// and blend them (bilinear PCF) instead of one texel per tap, so shadow edges are gradients
// instead of texel-sized steps at high resolutions.
CONFIG_DEFINE("Graphics", bool, ShadowFiltering, true, false);
// AdrenoGmemRendering: let Turnip (Adreno GPUs) render in tiles (GMEM). Off by default: direct
// (sysmem) rendering is faster for GTA IV's many small draws.
CONFIG_DEFINE("Graphics", bool, AdrenoGmemRendering, false, true);

// Cheats menu (ui/cheats_menu.cpp, issue #53): off unless CheatsMenu = true; CheatsMenuKey (an SDL
// key name, "F5" by default) opens and closes it.
CONFIG_DEFINE("Cheats", bool, CheatsMenu, false, false);
CONFIG_DEFINE("Cheats", std::string, CheatsMenuKey, "F5", false);

// The menus (launcher, PC settings, cheats; ui/menu_kit.h, ui/imgui_menu.h): MenuScale multiplies
// their size (0.5-2). Raise it on small handheld screens, e.g. 1.25.
CONFIG_DEFINE("Interface", float, MenuScale, 1.0f, false);

CONFIG_DEFINE_HIDDEN("Codes", bool, DisableDWMRoundedCorners, false, true);

