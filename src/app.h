#pragma once

#include <api/Liberty.h>
#include <user/config.h>

class App
{
public:
    static inline bool s_isInit;
    static inline bool s_isSkipIntro; // --skip-intro: no legal screen and logos at boot (kernel/io/rpf_overlay.cpp)
    static inline int s_episode; // Episodes from Liberty City: 1 The Lost and Damned, 2 The Ballad of Gay Tony, 0 not chosen yet (--episode)
    static inline bool s_isMissingDLC;
    static inline bool s_isLoading;
    static inline bool s_isSaving;
    static inline bool s_isSaveDataCorrupt;

    static inline GTA4::CGame* s_pApp;

    static inline ELanguage s_language;

    static inline double s_deltaTime;
    static inline double s_time = 0.0; // How much time elapsed since the game started.

    static void Restart(std::vector<std::string> restartArgs = {});
    static void Exit();
    // Clean exit from anywhere (window close, SIGTERM, the menu): waits up to 5 s for files the
    // game is writing (saves) to be closed, saves the configuration and exits. The game keeps
    // running meanwhile, so a save in progress can finish.
    static void RequestExit();
};

