#include <filesystem>
#include <cstdio>
#include <fmt/base.h>
#include <stdafx.h>
#include "xam.h"
#include "xdm.h"
#include <hid/hid.h>
#include <ui/imgui_menu.h>
#include <ui/game_window.h>
#include <kernel/io/rpf_overlay.h>
#include <patches/gta4_controls.h>
#include <user/game_menu_settings.h>
#include <app.h>
#include <game_info.h>
#include <cpu/guest_thread.h>
#include <ranges>
#include <array>
#include <vector>
#include <unordered_set>
#include "xxHashMap.h"
#include <user/paths.h>
#include <SDL3/SDL.h>
#include <os/logger.h>

// Set when gameplay starts after a save is loaded (see xenos_bridge.inl); used to time input recording/replay.
std::atomic<int64_t> g_gameplayStartNs{ 0 };
// Set while the game shows its world, of a new game as well as of a loaded save (g_gameplayStartNs is for
// saves and tests only), until another save is loaded; the mouse is captured then
// (hid/driver/sdl_hid.cpp). Set by the on-foot camera's first update (patches/gta4_camera_look.cpp) or,
// for a game that starts in a vehicle, by a second of 3D frames (gpu/xenos_bridge.inl).
std::atomic<bool> g_gameplayShown{ false };
extern std::atomic<bool> g_xenosCaptureActive; // gpu/xenos_bridge.inl
std::atomic<bool> g_captureRequested{ false }; // set by the capture key (ui/game_window.cpp)
// RELIBERTY_NEW_GAME=1 arms it from the start, for test runs that begin a new game without a save.
std::atomic<bool> g_gameplayStartArmed{ Debug::Get("NEW_GAME") != nullptr };
// Set while a SETUP file holds gameplay start (patches/gta4_script_commands.cpp): the pad reads idle.
std::atomic<bool> g_gameplayHeld{ false };

struct XamListener : KernelObject
{
    uint32_t id{};
    uint64_t areas{};
    std::vector<std::tuple<uint32_t, uint32_t>> notifications;

    XamListener(const XamListener&) = delete;
    XamListener& operator=(const XamListener&) = delete;

    XamListener();
    ~XamListener();
};

struct XamEnumeratorBase : KernelObject
{
    virtual uint32_t Next(void* buffer)
    {
        return -1;
    }
};

template<typename TIterator = std::vector<XHOSTCONTENT_DATA>::iterator>
struct XamEnumerator : XamEnumeratorBase
{
    uint32_t fetch;
    size_t size;
    TIterator position;
    TIterator begin;
    TIterator end;

    XamEnumerator() = default;
    XamEnumerator(uint32_t fetch, size_t size, TIterator begin, TIterator end) : fetch(fetch), size(size), position(begin), begin(begin), end(end)
    {

    }

    uint32_t Next(void* buffer) override
    {
        if (position == end)
        {
            return -1;
        }

        if (buffer == nullptr)
        {
            for (size_t i = 0; i < fetch; i++)
            {
                if (position == end)
                {
                    return i == 0 ? -1 : i;
                }

                ++position;
            }
        }

        for (size_t i = 0; i < fetch; i++)
        {
            if (position == end)
            {
                return i == 0 ? -1 : i;
            }

            memcpy(buffer, &*position, size);

            ++position;
            buffer = (void*)((size_t)buffer + size);
        }

        return fetch;
    }
};

std::array<xxHashMap<XHOSTCONTENT_DATA>, 3> gContentRegistry{};
std::unordered_set<XamListener*> gListeners{};
xxHashMap<std::string> gRootMap;

std::string_view XamGetRootPath(const std::string_view& root)
{
    const auto result = gRootMap.find(StringHash(root));

    if (result == gRootMap.end())
        return "";

    return result->second;
}

void XamRootCreate(const std::string_view& root, const std::string_view& path)
{
    gRootMap.emplace(StringHash(root), path);
}

XamListener::XamListener()
{
    gListeners.insert(this);
}

XamListener::~XamListener()
{
    gListeners.erase(this);
}

XCONTENT_DATA XamMakeContent(uint32_t type, const std::string_view& name)
{
    XCONTENT_DATA data{ 1, type };

    strncpy(data.szFileName, name.data(), sizeof(data.szFileName));

    return data;
}

void XamRegisterContent(const XCONTENT_DATA& data, const std::string_view& root)
{
    const auto idx = data.dwContentType - 1;

    gContentRegistry[idx].emplace(StringHash(data.szFileName), XHOSTCONTENT_DATA{ data }).first->second.szRoot = root;
}

void XamRegisterContent(uint32_t type, const std::string_view name, const std::string_view& root)
{
    XCONTENT_DATA data{ 1, type, {}, "" };

    strncpy(data.szFileName, name.data(), sizeof(data.szFileName));

    XamRegisterContent(data, root);
}

uint32_t XamNotifyCreateListener(uint64_t qwAreas)
{
    auto* listener = CreateKernelObject<XamListener>();

    listener->areas = qwAreas;

    return GetKernelHandle(listener);
}

void XamNotifyEnqueueEvent(uint32_t dwId, uint32_t dwParam)
{
    for (const auto& listener : gListeners)
    {
        if (((1 << MSG_AREA(dwId)) & listener->areas) == 0)
            continue;

        listener->notifications.emplace_back(dwId, dwParam);
    }
}

bool XNotifyGetNext(uint32_t hNotification, uint32_t dwMsgFilter, be<uint32_t>* pdwId, be<uint32_t>* pParam)
{
    auto& listener = *GetKernelObject<XamListener>(hNotification);

    if (dwMsgFilter)
    {
        for (size_t i = 0; i < listener.notifications.size(); i++)
        {
            if (std::get<0>(listener.notifications[i]) == dwMsgFilter)
            {
                if (pdwId)
                    *pdwId = std::get<0>(listener.notifications[i]);

                if (pParam)
                    *pParam = std::get<1>(listener.notifications[i]);

                listener.notifications.erase(listener.notifications.begin() + i);

                return true;
            }
        }
    }
    else
    {
        if (listener.notifications.empty())
            return false;

        if (pdwId)
            *pdwId = std::get<0>(listener.notifications[0]);

        if (pParam)
            *pParam = std::get<1>(listener.notifications[0]);

        listener.notifications.erase(listener.notifications.begin());

        return true;
    }

    return false;
}

uint32_t XamShowMessageBoxUI(uint32_t dwUserIndex, be<uint16_t>* wszTitle, be<uint16_t>* wszText, uint32_t cButtons,
    xpointer<be<uint16_t>>* pwszButtons, uint32_t dwFocusButton, uint32_t dwFlags, be<uint32_t>* pResult, XXOVERLAPPED* pOverlapped)
{
    *pResult = cButtons ? cButtons - 1 : 0;

#if _DEBUG
    assert("XamShowMessageBoxUI encountered!" && false);
#elif _WIN32
    // This code is Win32-only as it'll most likely crash, misbehave or
    // cause corruption due to using a different type of memory than what
    // wchar_t is on Linux. Windows uses 2 bytes while Linux uses 4 bytes.
    std::vector<std::wstring> texts{};

    texts.emplace_back(reinterpret_cast<wchar_t*>(wszTitle));
    texts.emplace_back(reinterpret_cast<wchar_t*>(wszText));

    for (size_t i = 0; i < cButtons; i++)
        texts.emplace_back(reinterpret_cast<wchar_t*>(pwszButtons[i].get()));

    for (auto& text : texts)
    {
        for (size_t i = 0; i < text.size(); i++)
            ByteSwapInplace(text[i]);
    }

    wprintf(L"[XamShowMessageBoxUI] !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n");
    wprintf(L"[XamShowMessageBoxUI] If you are encountering this message and the game has ceased functioning,\n");
    wprintf(L"[XamShowMessageBoxUI] !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n");
    wprintf(L"[XamShowMessageBoxUI] %ls\n", texts[0].c_str());
    wprintf(L"[XamShowMessageBoxUI] %ls\n", texts[1].c_str());
    wprintf(L"[XamShowMessageBoxUI] ");

    for (size_t i = 0; i < cButtons; i++)
    {
        wprintf(L"%ls", texts[2 + i].c_str());

        if (i != cButtons - 1)
            wprintf(L" | ");
    }

    wprintf(L"\n");
    wprintf(L"[XamShowMessageBoxUI] Defaulted to button: %d\n", pResult->get());
    wprintf(L"[XamShowMessageBoxUI] !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n");
#endif

    if (pOverlapped)
    {
        pOverlapped->dwCompletionContext = GuestThread::GetCurrentThreadId();
        pOverlapped->Error = 0;
        pOverlapped->Length = -1;
    }

    XamNotifyEnqueueEvent(9, 0);

    return 0;
}

uint32_t XamContentCreateEnumerator(uint32_t dwUserIndex, uint32_t DeviceID, uint32_t dwContentType,
    uint32_t dwContentFlags, uint32_t cItem, be<uint32_t>* pcbBuffer, be<uint32_t>* phEnum)
{
    if (dwUserIndex != 0)
    {
        GuestThread::SetLastError(ERROR_NO_SUCH_USER);
        return 0xFFFFFFFF;
    }

    LOGF_UTILITY("device={} type={} items={}", DeviceID, dwContentType, cItem);
    const auto& registry = gContentRegistry[dwContentType - 1];
    const auto& values = registry | std::views::values;
    auto* enumerator = CreateKernelObject<XamEnumerator<decltype(values.begin())>>(cItem, sizeof(_XCONTENT_DATA), values.begin(), values.end());

    if (pcbBuffer)
        *pcbBuffer = sizeof(_XCONTENT_DATA) * cItem;

    *phEnum = GetKernelHandle(enumerator);

    return 0;
}

// Stub for achievement enumeration - GTA IV specific
uint32_t XamUserCreateAchievementEnumerator(uint32_t titleId, uint32_t userIndex, uint32_t xuidCount,
    void* pxuid, uint32_t dwStartingIndex, uint32_t cItem, be<uint32_t>* pcbBuffer, be<uint32_t>* phEnum)
{
    // Stub - achievement enumeration not implemented yet
    // Return error to indicate no achievements available
    if (phEnum)
        *phEnum = 0;
    if (pcbBuffer)
        *pcbBuffer = 0;
    return ERROR_NO_MORE_FILES;
}

// Stub for XeKeys signature verification
uint32_t XeKeysConsoleSignatureVerification(void* signature, uint32_t signatureSize, void* data, uint32_t dataSize)
{
    // Stub - always return success (signature valid)
    return 0;
}

// Stub for internal enumeration helper
uint32_t XamGetPrivateEnumStructureFromHandle(uint32_t hEnum, void** ppEnumData)
{
    // Stub - return null
    if (ppEnumData)
        *ppEnumData = nullptr;
    return ERROR_INVALID_HANDLE;
}

uint32_t XamEnumerate(uint32_t hEnum, uint32_t dwFlags, void* pvBuffer, uint32_t cbBuffer, be<uint32_t>* pcItemsReturned, XXOVERLAPPED* pOverlapped)
{
    auto* enumerator = GetKernelObject<XamEnumeratorBase>(hEnum);
    const auto count = enumerator->Next(pvBuffer);

    if (count == -1)
    {
        if (pcItemsReturned)
            *pcItemsReturned = 0;
        return XamCompleteOverlapped(pOverlapped, ERROR_NO_MORE_FILES);
    }

    if (pcItemsReturned)
        *pcItemsReturned = count;

    return XamCompleteOverlapped(pOverlapped, ERROR_SUCCESS, count);
}

// Save data packages live in <save path>/<package name>/, with the package's XCONTENT_DATA (display name)
// in <package>/.xcontent, so they are found again by XamRegisterSaveContent after a restart.
static std::filesystem::path SaveContentPath(const char* fileName)
{
    return GetSavePath(true) / std::filesystem::path((const char8_t*)fileName);
}

void XamRegisterSaveContent()
{
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(GetSavePath(true), ec))
    {
        if (!entry.is_directory(ec))
            continue;

        XCONTENT_DATA data = XamMakeContent(XCONTENTTYPE_SAVEDATA, (const char*)entry.path().filename().u8string().c_str());
        if (FILE* f = OpenHostFile(entry.path() / ".xcontent", "rb"))
        {
            XCONTENT_DATA stored{};
            if (fread(&stored, sizeof(stored), 1, f) == 1 && strncmp(stored.szFileName, data.szFileName, sizeof(data.szFileName)) == 0)
                data = stored;
            fclose(f);
        }

        XamRegisterContent(data, (const char*)entry.path().u8string().c_str());
        LOGF_UTILITY("save package '{}'", data.szFileName);
    }
}

uint32_t XamContentCreateEx(uint32_t dwUserIndex, const char* szRootName, const XCONTENT_DATA* pContentData,
    uint32_t dwContentFlags, be<uint32_t>* pdwDisposition, be<uint32_t>* pdwLicenseMask,
    uint32_t dwFileCacheSize, uint64_t uliContentSize, PXXOVERLAPPED pOverlapped)
{
    constexpr uint32_t kOpenAlways = 4, kTruncateExisting = 5;

    auto& registry = gContentRegistry[pContentData->dwContentType - 1];
    const auto found = registry.find(StringHash(pContentData->szFileName));
    const bool exists = found != registry.end();
    const auto mode = dwContentFlags & 0xF;

    if (pContentData->dwContentType == XCONTENTTYPE_SAVEDATA)
    {
        std::string displayName;
        for (const auto& c : pContentData->szDisplayName)
        {
            const uint16_t ch = c;
            if (ch == 0)
                break;
            displayName += ch < 0x80 ? char(ch) : '?';
        }
        LOGF_UTILITY("root '{}' package '{}' mode {} exists={} overlapped={} name '{}'", szRootName, pContentData->szFileName,
            mode, exists, pOverlapped != nullptr, displayName);
        // Loading a save: input recording/replay is timed from the gameplay that follows.
        if (mode == OPEN_EXISTING && exists)
        {
            g_gameplayStartNs = 0;
            g_gameplayStartArmed = true;
            g_gameplayShown = false;
        }
    }

    uint32_t result = ERROR_SUCCESS;

    if (exists)
    {
        if (mode == CREATE_NEW)
        {
            result = ERROR_ALREADY_EXISTS;
        }
        else
        {
            if (pdwDisposition)
                *pdwDisposition = XCONTENT_EXISTING;

            // Overwriting a save (autosave or saving to a used slot) passes the new display name
            // ("<mission> - <date>"); keep it, as XAM does, so the load menu shows the new save.
            if (pContentData->dwContentType == XCONTENTTYPE_SAVEDATA && (mode == CREATE_ALWAYS || mode == kOpenAlways) &&
                memcmp(found->second.szDisplayName, pContentData->szDisplayName, sizeof(pContentData->szDisplayName)) != 0)
            {
                static_cast<XCONTENT_DATA&>(found->second) = *pContentData;
                if (FILE* f = OpenHostFile(std::filesystem::path((const char8_t*)found->second.szRoot.c_str()) / ".xcontent", "wb"))
                {
                    fwrite(pContentData, sizeof(*pContentData), 1, f);
                    fclose(f);
                }
                LOGF_UTILITY("updated display name of save package '{}'", pContentData->szFileName);
            }

            gRootMap.erase(StringHash(szRootName));
            XamRootCreate(szRootName, found->second.szRoot);
        }
    }
    else if (mode == CREATE_NEW || mode == CREATE_ALWAYS || mode == kOpenAlways)
    {
        if (pdwDisposition)
            *pdwDisposition = XCONTENT_NEW;

        std::filesystem::path rootPath;
        if (pContentData->dwContentType == XCONTENTTYPE_SAVEDATA)
            rootPath = SaveContentPath(pContentData->szFileName);
        else if (pContentData->dwContentType == XCONTENTTYPE_DLC)
            rootPath = GetUserPath() / "dlc";   // new content goes to user data, never into gamefiles/
        else
            rootPath = GetUserPath() / "content";

        std::error_code ec;
        std::filesystem::create_directories(rootPath, ec);

        if (pContentData->dwContentType == XCONTENTTYPE_SAVEDATA)
        {
            if (FILE* f = OpenHostFile(rootPath / ".xcontent", "wb"))
            {
                fwrite(pContentData, sizeof(*pContentData), 1, f);
                fclose(f);
            }
        }

        const std::string root = (const char*)rootPath.u8string().c_str();
        XamRegisterContent(*pContentData, root);

        gRootMap.erase(StringHash(szRootName));
        XamRootCreate(szRootName, root);
    }
    else
    {
        (void)kTruncateExisting;
        if (pdwDisposition)
            *pdwDisposition = XCONTENT_NEW;

        result = ERROR_PATH_NOT_FOUND;
    }

    if (pdwLicenseMask)
        *pdwLicenseMask = 0xFFFFFFFF;

    return XamCompleteOverlapped(pOverlapped, result);
}

uint32_t XamContentClose(const char* szRootName, XXOVERLAPPED* pOverlapped)
{
    gRootMap.erase(StringHash(szRootName));
    return XamCompleteOverlapped(pOverlapped, ERROR_SUCCESS);
}

uint32_t XamContentGetDeviceData(uint32_t DeviceID, XDEVICE_DATA* pDeviceData)
{
    pDeviceData->DeviceID = DeviceID;
    pDeviceData->DeviceType = XCONTENTDEVICETYPE_HDD;
    pDeviceData->ulDeviceBytes = 0x10000000;
    pDeviceData->ulDeviceFreeBytes = 0x10000000;
    constexpr char kName[] = "Hard Drive";
    for (size_t i = 0; i < sizeof(kName); i++)
        pDeviceData->wszName[i] = kName[i];

    return 0;
}

uint32_t XamInputGetCapabilities(uint32_t unk, uint32_t userIndex, uint32_t flags, XAMINPUT_CAPABILITIES* caps)
{
    if (userIndex != 0)
        return ERROR_NO_SUCH_USER;

    uint32_t result = hid::GetCapabilities(userIndex, caps);

    if (result == ERROR_SUCCESS)
    {
        ByteSwapInplace(caps->Flags);
        ByteSwapInplace(caps->Gamepad.wButtons);
        ByteSwapInplace(caps->Gamepad.sThumbLX);
        ByteSwapInplace(caps->Gamepad.sThumbLY);
        ByteSwapInplace(caps->Gamepad.sThumbRX);
        ByteSwapInplace(caps->Gamepad.sThumbRY);
        ByteSwapInplace(caps->Vibration.wLeftMotorSpeed);
        ByteSwapInplace(caps->Vibration.wRightMotorSpeed);
    }

    return result;
}

// Debugging aid: RELIBERTY_FUNC_TRACE=1 counts calls of every recompiled guest function. For each
// press of Y, the functions called during the following second are written to
// <debug dir>/ytrace.txt together with their call counts in the second before the press, so the
// code path a button triggers can be told apart from the per-frame background.
extern "C" uint32_t* g_ppcFuncTraceCounts = [] () -> uint32_t*
{
    const char* value = Debug::Get("FUNC_TRACE");
    if (value == nullptr || strtoul(value, nullptr, 0) == 0)
        return nullptr;
    return new uint32_t[g_game.codeSize / 4]();
}();

// RELIBERTY_FUNC_TRACE=1 traces Y; a hex button mask (e.g. 0x1000 for A) traces other buttons.
static const uint16_t g_traceButtons = [] () -> uint16_t
{
    const char* value = Debug::Get("FUNC_TRACE");
    const unsigned long mask = value ? strtoul(value, nullptr, 0) : 0;
    return mask > 1 ? uint16_t(mask) : uint16_t(XAMINPUT_GAMEPAD_Y);
}();



static void TraceButtonWindows(uint16_t buttons)
{
    if (g_ppcFuncTraceCounts == nullptr)
        return;

    using Clock = std::chrono::steady_clock;
    static const size_t kSlots = g_game.codeSize / 4;
    constexpr int kMaxWindows = 40;

    static std::mutex s_lock;
    static std::vector<uint32_t> s_baseline(kSlots), s_previousSecond(kSlots), s_windowStart(kSlots), s_preDelta(kSlots);
    static Clock::time_point s_baselineTime = Clock::now(), s_previousTime = s_baselineTime, s_pressTime, s_releaseTime;
    static bool s_windowOpen = false, s_held = false;
    static int s_windows = 0;
    static FILE* s_file = OpenHostFile(Debug::Live("ytrace.txt"), "w");

    std::lock_guard lock(s_lock);
    const auto now = Clock::now();
    const bool y = (buttons & g_traceButtons) != 0;
    const uint32_t* counts = g_ppcFuncTraceCounts;

    if (y && !s_held && !s_windowOpen && s_windows < kMaxWindows)
    {
        // Calls per function since the last baseline snapshot (up to ~2 s before the press).
        for (size_t i = 0; i < kSlots; i++)
            s_preDelta[i] = counts[i] - s_baseline[i];
        memcpy(s_windowStart.data(), counts, kSlots * 4);
        const float preSeconds = std::chrono::duration<float>(now - s_baselineTime).count();
        s_pressTime = now;
        s_releaseTime = {};
        s_windowOpen = true;
        fprintf(s_file, "# window %d pressed at %.3f s, baseline %.3f s before\n", s_windows,
            std::chrono::duration<double>(now.time_since_epoch()).count(), preSeconds);
    }
    if (!y && s_held && s_windowOpen)
        s_releaseTime = now;
    s_held = y;

    if (s_windowOpen && now - s_pressTime >= std::chrono::seconds(1))
    {
        const float held = s_releaseTime == Clock::time_point{} ? -1.0f : std::chrono::duration<float>(s_releaseTime - s_pressTime).count();
        fprintf(s_file, "# window %d: button held %.3f s (-1 = still held after 1 s)\n", s_windows, held);
        for (size_t i = 0; i < kSlots; i++)
        {
            const uint32_t after = counts[i] - s_windowStart[i];
            if (after != 0)
                fprintf(s_file, "%08X %u %u\n", uint32_t(g_game.codeBase + i * 4), after, s_preDelta[i]);
        }
        fprintf(s_file, "# end %d\n", s_windows);
        fflush(s_file);
        s_windowOpen = false;
        s_windows++;
        memcpy(s_baseline.data(), counts, kSlots * 4);
        memcpy(s_previousSecond.data(), counts, kSlots * 4);
        s_baselineTime = s_previousTime = now;
    }

    // Keep the baseline 1-2 s old while no window is open.
    if (!s_windowOpen && now - s_previousTime >= std::chrono::seconds(1))
    {
        s_baseline.swap(s_previousSecond);
        s_baselineTime = s_previousTime;
        memcpy(s_previousSecond.data(), counts, kSlots * 4);
        s_previousTime = now;
    }
}

void PumpSdlEventsForInput(); // kernel/imports.cpp

uint32_t XamInputGetState(uint32_t userIndex, uint32_t flags, XAMINPUT_STATE* state)
{
    if (userIndex != 0)
        return ERROR_NO_SUCH_USER;

    memset(state, 0, sizeof(*state));

    // In gameplay the main thread polls the pad every frame but no longer reaches the other places
    // that let SDL process window events, so keyboard input, the capture key, Alt+Enter and window
    // resizing would go stale. Process them here (every frame, for mouse look; only on the main thread).
    PumpSdlEventsForInput();

    if (hid::IsInputAllowed())
        hid::GetState(userIndex, state);

    // The keyboard and mouse drive the game's actions directly (patches/gta4_controls.cpp), not the pad (but for the phone keys, below).

    // Pause menu > Game > "Exit to <platform>" (kernel/io/rpf_overlay.cpp): the option jumps from the
    // Game screen to a screen single player never shows; seeing that switch, exit cleanly.
    if (const auto screens = RpfOverlay::MenuExitScreens())
    {
        static int32_t s_previous = -1;
        const int32_t screen = int32_t(ByteSwap(*static_cast<const uint32_t*>(g_memory.Translate(g_game.currentMenuScreen))));
        if (screen != s_previous)
        {
            if constexpr (Debug::kEnabled)
                LOGF_UTILITY("menu screen {} -> {}", s_previous, screen);
            if (s_previous == screens->game && screen == screens->exit)
            {
                LOGN("Exit selected in the Game menu");
                App::RequestExit();
            }
            s_previous = screen;
        }
        if (screens->settings >= 0)
            GameMenuSettings::Poll(screen, screens->settings, screens->game);
    }

    // Bug reports (dev builds with [Debug] TRACE_KEYBINDINGS = true): the capture key ("=" by
    // default, see ui/game_window.cpp), or L3 + R3 together, captures the current view for analysis into <debug dir>/captures/<date-time>/: frame.ppm (+ .f32), the sun shadow map, the stencil
    // and the reflection map, and reliberty.log with the next frame's full draw trace (marked
    // "capture N"). Uses the trace and screenshot live triggers of the Xenos bridge, one after
    // another. On handhelds, map a spare button to the key (e.g. Steam Input).
    {
        constexpr uint16_t combo = XAMINPUT_GAMEPAD_LEFT_THUMB | XAMINPUT_GAMEPAD_RIGHT_THUMB;
        static bool s_wasDown = false;
        static std::atomic<bool> s_busy{ false };
        static int s_count = 0;
        static const bool s_keys = Debug::Get("TRACE_KEYBINDINGS") != nullptr;
        bool down = Debug::kEnabled && s_keys && (state->Gamepad.wButtons & combo) == combo;
        if (g_captureRequested.exchange(false))
        {
            down = true;
            s_wasDown = false;
        }
        // RELIBERTY_CAPTURE_AT=<s>[,<s>...]: the same capture at those seconds after gameplay start
        // (for scripted tests).
        static std::vector<float> s_captureTimes = []
        {
            std::vector<float> times;
            if (const char* v = Debug::Get("CAPTURE_AT"))
                for (const char* p = v; *p != 0; )
                {
                    char* end = nullptr;
                    const float t = strtof(p, &end);
                    if (end == p) break;
                    times.push_back(t);
                    p = *end == ',' ? end + 1 : end;
                }
            return times;
        }();
        if (!s_captureTimes.empty())
        {
            const int64_t start = g_gameplayStartNs.load(std::memory_order_relaxed);
            const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (start != 0 && !s_busy && float(nowNs - start) * 1e-9f >= s_captureTimes.front())
            {
                s_captureTimes.erase(s_captureTimes.begin());
                down = true;
                s_wasDown = false;
            }
        }
        if (down && !s_wasDown && s_busy)
            LOGF_UTILITY("capture {} still in progress, key ignored", s_count);
        else if (down && !s_wasDown && !s_busy.exchange(true))
        {
            const int n = ++s_count;
            namespace fs = std::filesystem;
            const fs::path dir = Debug::LiveDirectory() / "captures" / [] {
                const std::time_t t = std::time(nullptr);
                char name[32];
                std::strftime(name, sizeof(name), "%Y%m%d-%H%M%S", std::localtime(&t));
                return std::string(name);
            }();
            std::error_code dirError;
            fs::create_directories(dir, dirError);
            LOGF_UTILITY("capture {}: tracing the next frame, writing to {}", n, dir.string());
            g_xenosCaptureActive = true;
            std::thread([n, dir]
            {
                std::error_code ec;
                // One image per request, through the bridge's screenshot trigger. A request that is not
                // picked up within 2 s (no present, e.g. loading screens) or not written within 2 s
                // (unknown resolve address: the map does not exist in this frame) is skipped, so a
                // capture always finishes in a few seconds.
                auto request = [&](const char* text, const char* suffix)
                {
                    using namespace std::chrono_literals;
                    auto waitFor = [&](auto condition)
                    {
                        for (int i = 0; i < 100; i++)
                        {
                            if (condition())
                                return true;
                            std::this_thread::sleep_for(20ms);
                        }
                        return condition();
                    };
                    fs::remove(Debug::Live("screenshot.ppm"), ec);
                    fs::remove(Debug::Live("screenshot.f32"), ec);
                    if (FILE* f = OpenHostFile(Debug::Live("screenshot.tmp"), "w")) { fputs(text, f); fclose(f); }
                    fs::rename(Debug::Live("screenshot.tmp"), Debug::Live("screenshot"), ec);
                    const std::string name = fmt::format("frame{}", suffix);
                    if (!waitFor([&] { return !fs::exists(Debug::Live("screenshot"), ec); }))
                    {
                        fs::remove(Debug::Live("screenshot"), ec);
                        LOGF_UTILITY("capture {}: {} skipped (no frame presented)", n, name);
                        return;
                    }
                    if (!waitFor([&] { return fs::exists(Debug::Live("screenshot.ppm"), ec); }))
                    {
                        LOGF_UTILITY("capture {}: {} skipped (not in this frame)", n, name);
                        return;
                    }
                    std::this_thread::sleep_for(50ms); // the .f32 is written right after the .ppm
                    const std::string base = (dir / name).string();
                    fs::rename(Debug::Live("screenshot.ppm"), base + ".ppm", ec);
                    if (fs::exists(Debug::Live("screenshot.f32"), ec))
                        fs::rename(Debug::Live("screenshot.f32"), base + ".f32", ec);
                    LOGF_UTILITY("capture {}: {}.ppm", n, name);
                };
                if (FILE* f = OpenHostFile(Debug::Live("trace"), "w")) fclose(f);
                request("", "");
                request("1A733000", "-shadow");
                request("1A733001", "-stencil"); // R = stencil after the sector passes (only the last sector should be 0x7F)
                request("19471000", "-reflection");
                if (fs::remove(Debug::Live("trace"), ec))
                    LOGF_UTILITY("capture {}: no frame presented, trace skipped", n);
                g_xenosCaptureActive = false;
                LOGF_UTILITY("capture {}: done ({})", n, dir.string());
                // Keep the log too (the trace is in it, and the launcher overwrites it next time).
                fflush(stdout);
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                fs::copy_file(Debug::Live("reliberty.log"), dir / "reliberty.log", fs::copy_options::overwrite_existing, ec);
                s_busy = false;
            }).detach();
        }
        s_wasDown = down;
    }

    // Testing aid: RELIBERTY_AUTOPRESS=1 alternately taps START and A (150 ms every second) from 20 s
    // after startup, so the game can be driven into gameplay without someone holding the device.
    // RELIBERTY_AUTOPRESS=<seconds>: stop pressing after that many seconds (1 = default of 75 s).
    static const int s_autoPressUntil = [] {
        const char* value = Debug::Get("AUTOPRESS");
        if (value == nullptr) return 0;
        const int seconds = atoi(value);
        return seconds > 20 ? seconds : 75;
    }();
    if (s_autoPressUntil != 0)
    {
        static const auto s_start = std::chrono::steady_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - s_start).count();
        if (ms > 20000 && ms < s_autoPressUntil * 1000ll && (ms % 1000) < 150)
            state->Gamepad.wButtons |= ms < 30000 ? XAMINPUT_GAMEPAD_START : XAMINPUT_GAMEPAD_A;
    }
    // Testing aid: RELIBERTY_AUTOPAD=<start s>,<end s>,<button>[;...] holds a pad button (A, B, X, Y,
    // START, BACK, LT, RT, UP, DOWN, LEFT, RIGHT) between two times counted from startup, for menus that
    // come before gameplay (e.g. the episode selection: "9,9.2,RIGHT;10,10.2,A").
    static const auto s_autoPad = [] {
        struct Press { float start, end; uint32_t button; }; // LT / RT: bits above the pad's 16
        std::vector<Press> presses;
        static constexpr std::pair<const char*, uint32_t> kButtons[] = {
            { "A", XAMINPUT_GAMEPAD_A }, { "B", XAMINPUT_GAMEPAD_B }, { "X", XAMINPUT_GAMEPAD_X }, { "Y", XAMINPUT_GAMEPAD_Y },
            { "START", XAMINPUT_GAMEPAD_START }, { "BACK", XAMINPUT_GAMEPAD_BACK }, { "LT", 1u << 16 }, { "RT", 1u << 17 },
            { "UP", XAMINPUT_GAMEPAD_DPAD_UP }, { "DOWN", XAMINPUT_GAMEPAD_DPAD_DOWN },
            { "LEFT", XAMINPUT_GAMEPAD_DPAD_LEFT }, { "RIGHT", XAMINPUT_GAMEPAD_DPAD_RIGHT } };
        const char* value = Debug::Get("AUTOPAD");
        float start = 0, end = 0;
        char name[16];
        int consumed = 0;
        while (value != nullptr && sscanf(value, "%f,%f,%15[A-Z]%n", &start, &end, name, &consumed) == 3)
        {
            for (const auto& [button, bit] : kButtons)
                if (strcmp(button, name) == 0)
                    presses.push_back({ start, end, bit });
            value += consumed;
            if (*value++ != ';')
                break;
        }
        return presses;
    }();
    if (!s_autoPad.empty())
    {
        static const auto s_start = std::chrono::steady_clock::now();
        const float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - s_start).count();
        for (const auto& press : s_autoPad)
            if (t >= press.start && t < press.end)
            {
                state->Gamepad.wButtons |= uint16_t(press.button);
                if (press.button & (1u << 16)) state->Gamepad.bLeftTrigger = 255;
                if (press.button & (1u << 17)) state->Gamepad.bRightTrigger = 255;
            }
    }

    // A SETUP file is running: no input until the replay starts after it (autopress would
    // otherwise open the pause menu).
    if (g_gameplayHeld.load(std::memory_order_relaxed))
        state->Gamepad = {};

    // Testing aid: RELIBERTY_AUTOSTICK=<start s>,<end s>,<lx>,<ly>,<rx>,<ry> holds the sticks
    // (values -1..1) between the two times; several segments can be separated by ';'.
    static const auto s_autoStick = [] {
        std::vector<std::array<float, 6>> segments;
        if (const char* value = Debug::Get("AUTOSTICK"))
        {
            std::array<float, 6> v{};
            int consumed = 0;
            while (sscanf(value, "%f,%f,%f,%f,%f,%f%n", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &consumed) == 6)
            {
                segments.push_back(v);
                value += consumed;
                if (*value != ';')
                    break;
                ++value;
            }
        }
        return segments;
    }();
    if (!s_autoStick.empty())
    {
        static const auto s_start = std::chrono::steady_clock::now();
        const float seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - s_start).count();
        for (const auto& v : s_autoStick)
        {
            if (seconds >= v[0] && seconds < v[1])
            {
                state->Gamepad.sThumbLX = int16_t(std::clamp(v[2], -1.0f, 1.0f) * 32767);
                state->Gamepad.sThumbLY = int16_t(std::clamp(v[3], -1.0f, 1.0f) * 32767);
                state->Gamepad.sThumbRX = int16_t(std::clamp(v[4], -1.0f, 1.0f) * 32767);
                state->Gamepad.sThumbRY = int16_t(std::clamp(v[5], -1.0f, 1.0f) * 32767);
            }
        }
    }

    // Testing aid: RELIBERTY_AUTOLOOK=<start s>,<end s>,<yaw rad/s>,<pitch rad/s>[;...] turns the
    // camera 1:1 through the same path as the mouse (hid::AddLookDelta; positive = right/up),
    // timed from gameplay start like the input replays. Each segment adds exactly
    // rate x (end - start), however the frames fall.
    static const auto s_autoLook = [] {
        std::vector<std::array<float, 4>> segments;
        if (const char* value = Debug::Get("AUTOLOOK"))
        {
            std::array<float, 4> v{};
            int consumed = 0;
            while (sscanf(value, "%f,%f,%f,%f%n", &v[0], &v[1], &v[2], &v[3], &consumed) == 4)
            {
                segments.push_back(v);
                value += consumed;
                if (*value != ';')
                    break;
                ++value;
            }
        }
        return segments;
    }();
    if (const int64_t start = g_gameplayStartNs.load(std::memory_order_relaxed); !s_autoLook.empty() && start != 0)
    {
        static float s_previous = 0.0f;
        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const float seconds = float(double(nowNs - start) * 1e-9);
        for (const auto& v : s_autoLook)
        {
            const float overlap = std::min(seconds, v[1]) - std::max(s_previous, v[0]);
            if (overlap > 0.0f)
                hid::AddLookDelta(v[2] * overlap, v[3] * overlap);
        }
        s_previous = seconds;
    }

    // Input recording/replay, timed from gameplay start (first 3D frames, see xenos_bridge.inl):
    //   RELIBERTY_INPUT_RECORD=<file>  writes "<ms> <buttons> <LT> <RT> <LX> <LY> <RX> <RY>" on every change
    //   RELIBERTY_INPUT_REPLAY=<file>  replaces the pad state with the recording (buttons included)
    // A walk recorded once can then be replayed by unattended tests.
    {
        static FILE* s_record = [] { const char* v = Debug::Get("INPUT_RECORD"); return v ? fopen(v, "w") : nullptr; }();
        struct Sample { int64_t ms; uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; };
        static const std::vector<Sample> s_replay = []
        {
            std::vector<Sample> samples;
            if (const char* v = Debug::Get("INPUT_REPLAY"))
            {
                if (FILE* f = fopen(v, "r"))
                {
                    long long ms; unsigned b, lt, rt; int lx, ly, rx, ry;
                    while (fscanf(f, "%lld %x %u %u %d %d %d %d", &ms, &b, &lt, &rt, &lx, &ly, &rx, &ry) == 8)
                        samples.push_back({ ms, uint16_t(b), uint8_t(lt), uint8_t(rt), int16_t(lx), int16_t(ly), int16_t(rx), int16_t(ry) });
                    fclose(f);
                }
                LOGF_UTILITY("input replay: {} samples from {}", samples.size(), v);
            }
            return samples;
        }();

        const int64_t start = g_gameplayStartNs.load(std::memory_order_relaxed);
        if (start != 0 && (s_record != nullptr || !s_replay.empty()))
        {
            const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            const int64_t ms = (nowNs - start) / 1000000;
            auto& pad = state->Gamepad;

            if (!s_replay.empty())
            {
                // Last sample at or before now; the pad is released after the recording ends.
                auto it = std::upper_bound(s_replay.begin(), s_replay.end(), ms, [](int64_t t, const Sample& sample) { return t < sample.ms; });
                const bool ended = it == s_replay.end() && ms > s_replay.back().ms + 1000;
                Sample sample{};
                if (it != s_replay.begin() && !ended)
                    sample = *std::prev(it);
                pad.wButtons = sample.buttons;
                pad.bLeftTrigger = sample.lt;
                pad.bRightTrigger = sample.rt;
                pad.sThumbLX = sample.lx;
                pad.sThumbLY = sample.ly;
                pad.sThumbRX = sample.rx;
                pad.sThumbRY = sample.ry;
            }

            if (s_record != nullptr)
            {
                static std::mutex s_lock;
                static Sample s_last{ -1 };
                static int64_t s_recordStart = 0;
                std::lock_guard lock(s_lock);
                if (s_recordStart != start)
                {
                    // A new load: keep only the input of the latest gameplay session.
                    s_recordStart = start;
                    s_record = freopen(nullptr, "w", s_record);
                    s_last = Sample{ -1 };
                }
                const Sample current{ ms, pad.wButtons, pad.bLeftTrigger, pad.bRightTrigger, pad.sThumbLX, pad.sThumbLY, pad.sThumbRX, pad.sThumbRY };
                if (s_record != nullptr && (s_last.ms < 0 || current.buttons != s_last.buttons || current.lt != s_last.lt || current.rt != s_last.rt ||
                    current.lx != s_last.lx || current.ly != s_last.ly || current.rx != s_last.rx || current.ry != s_last.ry))
                {
                    fprintf(s_record, "%lld %04x %u %u %d %d %d %d\n", (long long)ms, current.buttons, current.lt, current.rt,
                        current.lx, current.ly, current.rx, current.ry);
                    fflush(s_record);
                    s_last = current;
                }
            }
        }
    }

    // The cheats and settings menus take the pad while open (replays and AUTOSTICK included, so
    // tests can drive them); the game sees an idle pad.
    ImGuiMenu::SetPad(state->Gamepad.wButtons, state->Gamepad.sThumbLX, state->Gamepad.sThumbLY);
    if (ImGuiMenu::BlocksInput())
        state->Gamepad = {};

    // The phone keys as of the last game input update, a frame ago (patches/gta4_controls.cpp).
    state->Gamepad.wButtons |= GTA4Controls::PadButtons();

    state->Gamepad.wButtons &= ~hid::g_prohibitedButtons;

    if (hid::g_isLeftStickProhibited)
    {
        state->Gamepad.sThumbLX = 0;
        state->Gamepad.sThumbLY = 0;
    }

    if (hid::g_isRightStickProhibited)
    {
        state->Gamepad.sThumbRX = 0;
        state->Gamepad.sThumbRY = 0;
    }

    TraceButtonWindows(state->Gamepad.wButtons);

    ByteSwapInplace(state->Gamepad.wButtons);
    ByteSwapInplace(state->Gamepad.sThumbLX);
    ByteSwapInplace(state->Gamepad.sThumbLY);
    ByteSwapInplace(state->Gamepad.sThumbRX);
    ByteSwapInplace(state->Gamepad.sThumbRY);

    return ERROR_SUCCESS;
}

uint32_t XamInputSetState(uint32_t userIndex, uint32_t flags, XAMINPUT_VIBRATION* vibration)
{
    if (userIndex != 0)
        return ERROR_NO_SUCH_USER;

    if (!hid::IsInputDeviceController())
        return ERROR_SUCCESS;

    ByteSwapInplace(vibration->wLeftMotorSpeed);
    ByteSwapInplace(vibration->wRightMotorSpeed);

    return hid::SetState(userIndex, vibration);
}
