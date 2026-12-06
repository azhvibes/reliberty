// reliberty-builder: the window that builds the game from the player's game files (issue #92).
// The engine bundle is the folder this executable is in; reliberty-builder-cli is the same
// builder on the command line.
//
//   reliberty-builder [--game-files <folder>] [--output <folder>] [--copy-game-files] [--bundle <folder>]
//
// The options fill in the form. For tests: --start builds at once, and --screenshots <folder>
// draws offscreen (no window is shown) and saves a PNG whenever the screen changes and every few
// seconds while building, then quits when the build ends.
//
// The release's single reliberty-builder.exe (RELIBERTY_BUILDER_PACKED) carries its bundle and
// unpacks it on the first start (payload.cpp); --bundle still points it at another one.

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <imgui.h>
#include <backends/imgui_impl_sdl3.h>
#include <misc/cpp/imgui_stdlib.h>

#include "builder.h"
#ifdef RELIBERTY_BUILDER_PACKED
#include "payload.h"
#endif
#include "process.h"
#include "render.h"
#include "svg.h"
#include "vulkan_check.h"

#include <array>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

namespace fs = std::filesystem;

namespace
{
    const unsigned char kIconSvg[] = {
#embed <reliberty-icon.svg>
    };
    const unsigned char kLogoSvg[] = {
#embed <reliberty-logo-dark.svg>
    };
    const unsigned char kFont[] = {
#embed <Roboto-Medium.ttf>
    };

    std::string_view Text(const unsigned char* data, size_t size)
    {
        return { reinterpret_cast<const char*>(data), size };
    }

    // Colours of the logo (docs/logo).
    constexpr ImVec4 Rgb(uint32_t rgb, float alpha = 1.0f)
    {
        return ImVec4(float((rgb >> 16) & 0xFF) / 255.0f, float((rgb >> 8) & 0xFF) / 255.0f, float(rgb & 0xFF) / 255.0f, alpha);
    }
    constexpr ImVec4 kBackground = Rgb(0x0E1A22);
    constexpr ImVec4 kPanel = Rgb(0x16303A);
    constexpr ImVec4 kTealDark = Rgb(0x2F7A6C);
    constexpr ImVec4 kTeal = Rgb(0x5FB3A1);
    constexpr ImVec4 kTealLight = Rgb(0x9AD8C8);
    constexpr ImVec4 kText = Rgb(0xEAF4F1);
    constexpr ImVec4 kTextDim = Rgb(0x8FA9A6);
    constexpr ImVec4 kFlame = Rgb(0xFF7A2F);
    constexpr ImVec4 kFlameLight = Rgb(0xFFB13B);
    constexpr ImVec4 kError = Rgb(0xFF5A4E);

    constexpr float kBaseFont = 17.0f;

#ifdef _WIN32
    constexpr const char* kGameExe = "reliberty.exe";
#else
    constexpr const char* kGameExe = "reliberty";
#endif

    std::string PathString(const fs::path& path)
    {
        const std::u8string text = path.u8string();
        return std::string(text.begin(), text.end());
    }

    fs::path StringPath(const std::string& text)
    {
        return fs::path(std::u8string(text.begin(), text.end()));
    }

    std::string FormatSize(uint64_t bytes)
    {
        char text[32];
        if (bytes >= (1ull << 30))
            snprintf(text, sizeof(text), "%.1f GB", double(bytes) / double(1ull << 30));
        else
            snprintf(text, sizeof(text), "%llu MB", (unsigned long long)(bytes >> 20));
        return text;
    }

    std::string FormatTime(double seconds)
    {
        char text[32];
        snprintf(text, sizeof(text), "%d:%02d", int(seconds) / 60, int(seconds) % 60);
        return text;
    }

    // A value computed on a thread of its own from an input that the form changes: a newer
    // input replaces the pending one, and a result for an older input is dropped.
    template <typename Input, typename Value>
    class Background
    {
    public:
        explicit Background(std::function<Value(const Input&)> compute) : m_compute(std::move(compute)) {}

        ~Background()
        {
            if (m_thread.joinable())
                m_thread.join();
        }

        // Starts computing for `input` unless that is the input already computed or computing.
        void Request(const Input& input)
        {
            if (m_requested && *m_requested == input)
                return;
            m_requested = input;
            m_value.reset();
            Restart();
        }

        // Computes again for the same input.
        void Refresh()
        {
            if (m_requested)
                Restart();
        }

        // The value for the latest input, once it is ready.
        const std::optional<Value>& Get()
        {
            if (m_future.valid() && m_future.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            {
                auto [input, value] = m_future.get();
                if (m_requested && input == *m_requested)
                    m_value = std::move(value);
                else if (m_requested)
                    Restart();
            }
            if (!m_future.valid() && m_pending)
                Restart();
            return m_value;
        }

        bool Busy() const { return m_future.valid() || m_pending; }

    private:
        void Restart()
        {
            if (m_future.valid())
            {
                // The running computation finishes first; Get() starts the next one.
                m_pending = true;
                return;
            }
            m_pending = false;
            if (m_thread.joinable())
                m_thread.join();
            std::promise<std::pair<Input, Value>> promise;
            m_future = promise.get_future();
            m_thread = std::thread([compute = m_compute, input = *m_requested, promise = std::move(promise)]() mutable
            {
                Value value = compute(input);
                promise.set_value({ input, std::move(value) });
            });
        }

        std::function<Value(const Input&)> m_compute;
        std::optional<Input> m_requested;
        std::optional<Value> m_value;
        std::future<std::pair<Input, Value>> m_future;
        std::thread m_thread;
        bool m_pending = false;
    };

    struct GameCheck
    {
        bool ok = false;
        std::string message;
        uint64_t size = 0; // all files, for copying
    };

    struct SpaceCheck
    {
        bool known = false;
        uint64_t available = 0;
        bool existingBuild = false; // a reliberty build is already there (it is updated)
        bool otherFiles = false;    // the folder has other files in it
    };

    // The nearest folder of `path` that exists (the output folder is created by the build).
    fs::path ExistingAncestor(fs::path path)
    {
        std::error_code ec;
        while (!path.empty() && !fs::exists(path, ec))
        {
            if (path == path.parent_path())
                return {};
            path = path.parent_path();
        }
        return path;
    }

    // The processor's name, shortened ("AMD Ryzen 7 5700X", "Intel Core i7-13700K").
    std::string CpuName()
    {
        static const std::string name = []
        {
            std::string text;
#if defined(__x86_64__) || defined(__i386__)
            unsigned regs[12] = {};
            if (__get_cpuid_max(0x80000000, nullptr) >= 0x80000004)
            {
                for (unsigned i = 0; i < 3; i++)
                    __get_cpuid(0x80000002 + i, &regs[i * 4], &regs[i * 4 + 1], &regs[i * 4 + 2], &regs[i * 4 + 3]);
                text.assign(reinterpret_cast<const char*>(regs), sizeof(regs));
                text.resize(strnlen(text.c_str(), text.size()));
            }
#elif defined(__linux__)
            // Arm boards name the board, not the core ("Raspberry Pi 5 Model B Rev 1.0").
            std::ifstream model("/proc/device-tree/model");
            std::getline(model, text, '\0');
#endif
            for (const char* noise : { "(R)", "(TM)", "(tm)", " CPU" })
            {
                for (size_t at; (at = text.find(noise)) != std::string::npos;)
                    text.erase(at, strlen(noise));
            }
            for (const char* tail : { " w/ ", " with ", " @ " })
            {
                if (const size_t at = text.find(tail); at != std::string::npos)
                    text.resize(at);
            }
            // AMD desktop parts end in "8-Core Processor", others in "Processor".
            if (const size_t at = text.find("-Core Processor"); at != std::string::npos)
                text.resize(text.rfind(' ', at) == std::string::npos ? at : text.rfind(' ', at));
            if (const size_t at = text.rfind(" Processor"); at != std::string::npos && at + 10 >= text.size())
                text.resize(at);
            std::string squeezed;
            for (char c : text)
            {
                if (c != ' ' || (!squeezed.empty() && squeezed.back() != ' '))
                    squeezed += c;
            }
            while (!squeezed.empty() && squeezed.back() == ' ')
                squeezed.pop_back();
            return squeezed.empty() ? std::string("Processor") : squeezed;
        }();
        return name;
    }

    struct StepInfo
    {
        Builder::Step id;
        const char* label;
        float weight; // share of a typical build's time, for the overall bar
    };

    constexpr std::array kSteps = {
        StepInfo{ Builder::Step::CheckGameFiles, "Check the game files", 1 },
        StepInfo{ Builder::Step::ExtractShaders, "Extract the shaders", 3 },
        StepInfo{ Builder::Step::RecompileCode, "Recompile the game's code", 14 },
        StepInfo{ Builder::Step::RecompileShaders, "Recompile the shaders", 8 },
        StepInfo{ Builder::Step::Compile, "Compile", 62 },
        StepInfo{ Builder::Step::Link, "Link", 9 },
        StepInfo{ Builder::Step::PlaceGameFiles, "Place the game files", 2 },
        StepInfo{ Builder::Step::CleanUp, "Clean up", 1 },
    };

    enum class Screen
    {
        Unpacking, // the release exe's first start (payload.h)
        Setup,
        Building,
        Finished,
        Failed,
    };

    class App
    {
    public:
        bool Init(int argc, char** argv);
        void Run();
        void Shutdown();

    private:
        void ParseArguments(int argc, char** argv);
        void LoadSettings(bool saved);
        void SaveSettings() const;
        void ApplyScale();
        void Frame();
        void Header();
        void UnpackingScreen();
        void SetupScreen();
        void BuildingScreen();
        void FinishedScreen();
        void FailedScreen();
        void StartBuild();
        void FinishBuild();
        void PickFolder(std::string* target, const std::string& current);
        void OpenFolder(const fs::path& path);
        void Screenshot();
        void FitWindow();

        bool PrimaryButton(const char* label, const ImVec2& size = ImVec2(0, 0), bool enabled = true);
        // state: 1 ok, 0 working, -1 problem, 2 warning, 3 not yet known; the tooltip shows on hover.
        void StatusLine(int state, const std::string& text, const std::string& tooltip = {});

        SDL_Window* m_window = nullptr;
        SDL_Renderer* m_renderer = nullptr;
        SDL_Texture* m_logo = nullptr;
        ImVec2 m_logoSize;
        ImFont* m_font = nullptr;
        ImFont* m_titleFont = nullptr;
        float m_scale = 0; // display scale the fonts and textures were made for
        float m_setupHeight = 0; // window height the setup screen needs (window coordinates)
        float m_checksHeight = 0; // the setup screen's box of checks, as last drawn
        bool m_quit = false;

        fs::path m_bundle;
        bool m_bundleGiven = false; // --bundle
        std::future<fs::path> m_unpack;
        std::string m_unpackError;
        std::string m_gameFiles, m_output;
        Builder::GameFilesMode m_mode = Builder::GameFilesMode::Link;
        int m_jobs = 0;

        Background<std::string, GameCheck> m_gameCheck;
        Background<std::string, SpaceCheck> m_spaceCheck;
        std::future<VulkanCheck::Result> m_vulkanFuture;
        std::optional<VulkanCheck::Result> m_vulkan;
        std::chrono::steady_clock::time_point m_spaceTime;

        // Folder dialogs answer on another thread.
        std::mutex m_dialogMutex;
        std::string* m_dialogTarget = nullptr;
        std::optional<std::string> m_dialogResult;

        Screen m_screen = Screen::Setup;
        std::thread m_worker;
        std::atomic<bool> m_cancel = false;
        std::atomic<bool> m_workerDone = false;
        std::mutex m_progressMutex;
        Builder::Progress m_progress;
        std::deque<std::string> m_log;
        std::string m_error;
        std::string m_notice; // shown on the setup screen (a cancelled build)
        std::chrono::steady_clock::time_point m_buildStart;
        double m_buildSeconds = 0;
        fs::path m_builtOutput;

        bool m_startNow = false;
        fs::path m_screenshots;
        int m_screenshotIndex = 0;
        Screen m_drawnScreen = Screen::Setup; // the screen this frame shows
        Screen m_screenshotScreen = Screen::Setup;
        int m_screenshotChanged = 0;
        bool m_screenshotTaken = false;
        std::chrono::steady_clock::time_point m_screenshotTime;
        int m_frame = 0;
        int m_quitFrame = -1;

    public:
        App()
            : m_gameCheck([this](const std::string& folder) -> GameCheck
              {
                  GameCheck check;
                  if (folder.empty())
                      return check;
                  const fs::path path = StringPath(folder);
                  check.message = Builder::CheckGameFiles(m_bundle, path);
                  check.ok = check.message.empty();
                  if (check.ok)
                  {
                      std::error_code ec;
                      for (auto it = fs::recursive_directory_iterator(path, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
                      {
                          if (it->is_regular_file(ec))
                              check.size += it->file_size(ec);
                      }
                      check.message = "Grand Theft Auto IV for Xbox 360, a supported version (" + FormatSize(check.size) + ")";
                  }
                  return check;
              }),
              m_spaceCheck([](const std::string& folder) -> SpaceCheck
              {
                  SpaceCheck check;
                  if (folder.empty())
                      return check;
                  std::error_code ec;
                  // A relative --output: its ancestors are found from the working folder (the
                  // build resolves it the same way), not by walking up to an empty path.
                  const fs::path path = fs::absolute(StringPath(folder), ec);
                  const fs::path existing = ExistingAncestor(path);
                  if (existing.empty())
                      return check;
                  const fs::space_info space = fs::space(existing, ec);
                  check.known = !ec;
                  check.available = space.available;
                  check.existingBuild = fs::exists(path / kGameExe, ec) || fs::exists(path / ".reliberty-build", ec);
                  if (fs::is_directory(path, ec))
                  {
                      for (const auto& entry : fs::directory_iterator(path, ec))
                      {
                          const fs::path name = entry.path().filename();
                          if (name != kGameExe && name != ".reliberty-build" && name != "gamefiles" && name != "gamefiles.partial")
                              check.otherFiles = true;
                      }
                  }
                  return check;
              })
        {
        }
    };

    bool App::Init(int argc, char** argv)
    {
        m_bundle = Builder::ExecutableDirectory();
        // Test runs (--screenshots) neither read nor change the player's saved form.
        bool test = false;
        for (int i = 1; i < argc; i++)
            test |= std::string_view(argv[i]) == "--screenshots";
        LoadSettings(!test);
        ParseArguments(argc, argv);
#ifdef RELIBERTY_BUILDER_PACKED
        if (!m_bundleGiven)
        {
            m_screen = Screen::Unpacking;
            m_unpack = std::async(std::launch::async, [this] { return Payload::Extract(m_unpackError); });
        }
#endif
        m_vulkanFuture = std::async(std::launch::async, VulkanCheck::Run);

        SDL_SetHint(SDL_HINT_APP_ID, "reliberty-builder");
        if (!m_screenshots.empty())
        {
            // Set here rather than from the environment: Wine does not pass SDL_VIDEO_DRIVER on.
            SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
            SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
        }
        SDL_SetAppMetadata("reliberty builder", nullptr, "io.github.azhvibes.reliberty.builder");
        if (!SDL_Init(SDL_INIT_VIDEO))
        {
            fprintf(stderr, "reliberty-builder: SDL_Init failed: %s\n", SDL_GetError());
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "reliberty builder", SDL_GetError(), nullptr);
            return false;
        }

        const float displayScale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
        const float startScale = displayScale > 0 ? displayScale : 1.0f;
        m_window = SDL_CreateWindow("reliberty builder", int(760 * startScale), int(640 * startScale),
            SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN);
        if (m_window == nullptr)
        {
            fprintf(stderr, "reliberty-builder: no window: %s\n", SDL_GetError());
            return false;
        }
        SDL_SetWindowMinimumSize(m_window, int(560 * startScale), int(480 * startScale));
        m_renderer = SDL_CreateRenderer(m_window, nullptr);
        if (m_renderer == nullptr)
        {
            fprintf(stderr, "reliberty-builder: no renderer: %s\n", SDL_GetError());
            return false;
        }
        SDL_SetRenderVSync(m_renderer, 1);

        const Svg::Image icon = Svg::Rasterize(Text(kIconSvg, sizeof(kIconSvg)), 256);
        if (!icon.rgba.empty())
        {
            SDL_Surface* surface = SDL_CreateSurfaceFrom(icon.width, icon.height, SDL_PIXELFORMAT_RGBA32,
                const_cast<uint8_t*>(icon.rgba.data()), icon.width * 4);
            SDL_SetWindowIcon(m_window, surface);
            SDL_DestroySurface(surface);
        }

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        ImGui_ImplSDL3_InitForSDLRenderer(m_window, m_renderer);
        ApplyScale();
        // Shown after the second frame, once the window is as tall as the form (FitWindow).
        return true;
    }

    void App::ParseArguments(int argc, char** argv)
    {
        for (int i = 1; i < argc; i++)
        {
            const std::string arg = argv[i];
            const bool hasValue = i + 1 < argc;
            if (arg == "--game-files" && hasValue)
                m_gameFiles = argv[++i];
            else if (arg == "--output" && hasValue)
                m_output = argv[++i];
            else if (arg == "--bundle" && hasValue)
            {
                m_bundle = StringPath(argv[++i]);
                m_bundleGiven = true;
            }
            else if (arg == "--copy-game-files")
                m_mode = Builder::GameFilesMode::Copy;
            else if (arg == "--start")
                m_startNow = true;
            else if (arg == "--screenshots" && hasValue)
                m_screenshots = StringPath(argv[++i]);
            else
                fprintf(stderr, "reliberty-builder: unknown option %s (reliberty-builder-cli is the command line)\n", arg.c_str());
        }
    }

    // The form's last values, in the user's settings folder (SDL_GetPrefPath).
    fs::path SettingsFile()
    {
        char* folder = SDL_GetPrefPath("reliberty", "builder");
        if (folder == nullptr)
            return {};
        fs::path path = StringPath(folder) / "settings.ini";
        SDL_free(folder);
        return path;
    }

    void App::LoadSettings(bool saved)
    {
        // Until the player picks one: Games/reliberty in their home folder.
        if (const char* home = SDL_GetUserFolder(SDL_FOLDER_HOME))
            m_output = PathString(StringPath(home) / "Games" / "reliberty");
        const fs::path file = saved ? SettingsFile() : fs::path();
        if (file.empty())
            return;
        std::ifstream in(file);
        for (std::string line; std::getline(in, line);)
        {
            const size_t equals = line.find('=');
            if (equals == std::string::npos)
                continue;
            const std::string key = line.substr(0, equals), value = line.substr(equals + 1);
            if (key == "game_files")
                m_gameFiles = value;
            else if (key == "output" && !value.empty())
                m_output = value;
            else if (key == "copy_game_files")
                m_mode = value == "1" ? Builder::GameFilesMode::Copy : Builder::GameFilesMode::Link;
        }
    }

    void App::SaveSettings() const
    {
        const fs::path file = m_screenshots.empty() ? SettingsFile() : fs::path();
        if (file.empty())
            return;
        std::ofstream out(file, std::ios::trunc);
        out << "game_files=" << m_gameFiles << "\n"
            << "output=" << m_output << "\n"
            << "copy_game_files=" << (m_mode == Builder::GameFilesMode::Copy ? 1 : 0) << "\n";
    }

    // Fonts, style and the logo for the window's display scale (again when it moves to a
    // display with another scale).
    void App::ApplyScale()
    {
        float scale = SDL_GetWindowDisplayScale(m_window);
        if (scale <= 0)
            scale = 1.0f;
        if (scale == m_scale)
            return;
        m_scale = scale;
        // imgui works in window coordinates; on displays where they are not pixels (Wayland,
        // macOS), fonts and textures are made at the pixel size and drawn scaled down.
        float density = SDL_GetWindowPixelDensity(m_window);
        if (density <= 0)
            density = 1.0f;
        const float ui = scale / density;

        ImGuiIO& io = ImGui::GetIO();
        io.Fonts->Clear();
        ImFontConfig config;
        config.FontDataOwnedByAtlas = false;
        config.OversampleH = 2;
        static const ImWchar ranges[] = { 0x0020, 0x024F, 0x2013, 0x2026, 0x2190, 0x2193, 0 };
        m_font = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(kFont), int(sizeof(kFont)), kBaseFont * scale, &config, ranges);
        m_titleFont = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(kFont), int(sizeof(kFont)), kBaseFont * 1.45f * scale, &config, ranges);
        io.FontGlobalScale = 1.0f / density;
        io.Fonts->Build();
        Render::CreateFontTexture(m_renderer);

        ImGuiStyle& style = ImGui::GetStyle();
        style = ImGuiStyle();
        style.WindowPadding = ImVec2(28, 22);
        style.FramePadding = ImVec2(10, 7);
        style.ItemSpacing = ImVec2(10, 9);
        style.ItemInnerSpacing = ImVec2(8, 6);
        style.FrameRounding = 6;
        style.ChildRounding = 8;
        style.GrabRounding = 6;
        style.PopupRounding = 6;
        style.ScrollbarRounding = 6;
        style.ScrollbarSize = 12;
        style.WindowBorderSize = 0;
        style.ChildBorderSize = 0;
        style.FrameBorderSize = 1;
        style.ScaleAllSizes(ui);

        ImVec4* colors = style.Colors;
        colors[ImGuiCol_WindowBg] = kBackground;
        colors[ImGuiCol_ChildBg] = kPanel;
        colors[ImGuiCol_PopupBg] = kPanel;
        colors[ImGuiCol_Text] = kText;
        colors[ImGuiCol_TextDisabled] = kTextDim;
        colors[ImGuiCol_FrameBg] = Rgb(0x0B151C);
        colors[ImGuiCol_FrameBgHovered] = Rgb(0x10232B);
        colors[ImGuiCol_FrameBgActive] = Rgb(0x10232B);
        colors[ImGuiCol_Border] = Rgb(0x2F7A6C, 0.45f);
        colors[ImGuiCol_Button] = Rgb(0x1F3F4A);
        colors[ImGuiCol_ButtonHovered] = Rgb(0x285260);
        colors[ImGuiCol_ButtonActive] = kTealDark;
        colors[ImGuiCol_Header] = Rgb(0x1F3F4A);
        colors[ImGuiCol_HeaderHovered] = Rgb(0x285260);
        colors[ImGuiCol_HeaderActive] = kTealDark;
        colors[ImGuiCol_CheckMark] = kTealLight;
        colors[ImGuiCol_SliderGrab] = kTeal;
        colors[ImGuiCol_SliderGrabActive] = kTealLight;
        colors[ImGuiCol_PlotHistogram] = kTeal;
        colors[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
        colors[ImGuiCol_ScrollbarGrab] = Rgb(0x2F7A6C, 0.6f);
        colors[ImGuiCol_ScrollbarGrabHovered] = kTealDark;
        colors[ImGuiCol_ScrollbarGrabActive] = kTeal;
        colors[ImGuiCol_Separator] = Rgb(0x2F7A6C, 0.5f);
        colors[ImGuiCol_TextSelectedBg] = Rgb(0x5FB3A1, 0.35f);
        colors[ImGuiCol_NavHighlight] = kTealLight;

        // The logo across the header, rasterized at the pixels it covers.
        if (m_logo != nullptr)
            SDL_DestroyTexture(m_logo);
        m_logo = nullptr;
        const float logoWidth = 360.0f * ui;
        const Svg::Image logo = Svg::Rasterize(Text(kLogoSvg, sizeof(kLogoSvg)), int(std::lround(logoWidth * density)));
        if (!logo.rgba.empty())
        {
            m_logo = Render::CreateTexture(m_renderer, logo.width, logo.height, logo.rgba.data());
            m_logoSize = ImVec2(logoWidth, logoWidth * float(logo.height) / float(logo.width));
        }
    }

    void App::Run()
    {
        while (!m_quit)
        {
            SDL_Event event;
            // Idle on the setup screen until something happens; redraw continuously while
            // building (progress) or while a check is running (its spinner).
            const bool animate = m_screen == Screen::Building || m_screen == Screen::Unpacking || m_gameCheck.Busy() || !m_vulkan || !m_screenshots.empty();
            if (!animate && SDL_WaitEventTimeout(&event, 500))
                SDL_PushEvent(&event);
            while (SDL_PollEvent(&event))
            {
                ImGui_ImplSDL3_ProcessEvent(&event);
                if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                    m_quit = true;
                if (event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED)
                    ApplyScale();
            }
            const auto frameStart = std::chrono::steady_clock::now();
            Frame();
            // At most ~60 frames a second where the renderer has no vsync (software, offscreen):
            // the compiles need the processors.
            const auto frameTime = std::chrono::steady_clock::now() - frameStart;
            if (frameTime < std::chrono::milliseconds(16))
                std::this_thread::sleep_for(std::chrono::milliseconds(16) - frameTime);
            if (m_quitFrame >= 0 && m_frame >= m_quitFrame)
                m_quit = true;
        }
    }

    void App::Shutdown()
    {
        if (m_worker.joinable())
        {
            m_cancel = true;
            m_worker.join();
        }
        if (m_vulkanFuture.valid())
            m_vulkanFuture.wait();
        if (m_logo != nullptr)
            SDL_DestroyTexture(m_logo);
        if (ImGui::GetCurrentContext() != nullptr)
        {
            Render::DestroyFontTexture();
            ImGui_ImplSDL3_Shutdown();
            ImGui::DestroyContext();
        }
        if (m_renderer != nullptr)
            SDL_DestroyRenderer(m_renderer);
        if (m_window != nullptr)
            SDL_DestroyWindow(m_window);
        SDL_Quit();
    }

    void App::Frame()
    {
        if (m_vulkanFuture.valid() && m_vulkanFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            m_vulkan = m_vulkanFuture.get();
        {
            std::lock_guard lock(m_dialogMutex);
            if (m_dialogResult && m_dialogTarget != nullptr)
                *m_dialogTarget = *m_dialogResult;
            m_dialogResult.reset();
        }
        if (m_workerDone)
            FinishBuild();
        if (m_unpack.valid() && m_unpack.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            m_bundle = m_unpack.get();
            if (m_bundle.empty())
            {
                m_error = "Could not unpack the builder: " + m_unpackError;
                m_screen = Screen::Failed;
            }
            else
                m_screen = Screen::Setup;
        }

        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->Pos);
        ImGui::SetNextWindowSize(viewport->Size);
        ImGui::Begin("reliberty builder", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
        ImGui::PushFont(m_font);
        Header();
        m_drawnScreen = m_screen;
        switch (m_screen)
        {
        case Screen::Unpacking: UnpackingScreen(); break;
        case Screen::Setup: SetupScreen(); break;
        case Screen::Building: BuildingScreen(); break;
        case Screen::Finished: FinishedScreen(); break;
        case Screen::Failed: FailedScreen(); break;
        }
        ImGui::PopFont();
        ImGui::End();
        ImGui::Render();

        SDL_SetRenderDrawColorFloat(m_renderer, kBackground.x, kBackground.y, kBackground.z, 1.0f);
        SDL_RenderClear(m_renderer);
        Render::Draw(m_renderer, ImGui::GetDrawData());
        Screenshot();
        SDL_RenderPresent(m_renderer);
        FitWindow();
        m_frame++;
    }

    // The window is never shorter than the setup form, with room under its box of checks: its height
    // depends on the font size, the display scale and where the text wraps, so it is measured.
    void App::FitWindow()
    {
        if (m_setupHeight > 0)
        {
            const int needed = int(std::ceil(m_setupHeight));
            int minWidth = 0, minHeight = 0, width = 0, height = 0;
            SDL_GetWindowMinimumSize(m_window, &minWidth, &minHeight);
            if (minHeight != needed)
                SDL_SetWindowMinimumSize(m_window, minWidth, needed);
            SDL_GetWindowSize(m_window, &width, &height);
            // It opens exactly that tall (frame 1: the box of checks is measured in frame 0), so
            // it fits screens of 720 lines; later it only grows.
            if (height < needed || (m_frame == 1 && height != needed))
                SDL_SetWindowSize(m_window, width, needed);
        }
        if (m_frame == 1)
            SDL_ShowWindow(m_window);
    }

    void App::Header()
    {
        const float width = ImGui::GetContentRegionAvail().x;
        if (m_logo != nullptr)
        {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (width - m_logoSize.x) * 0.5f);
            ImGui::Image(ImTextureID(m_logo), m_logoSize);
        }
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
    }

    // A small mark before a line of text: a tick, a spinner, a cross, an exclamation mark or a
    // circle.
    void App::StatusLine(int state, const std::string& text, const std::string& tooltip)
    {
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const float size = ImGui::GetFontSize();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const ImVec2 center(at.x + size * 0.5f, at.y + size * 0.55f);
        const float thickness = std::max(1.5f, size * 0.12f);
        ImVec4 color = kTextDim;
        switch (state)
        {
        case 1:
            color = kTeal;
            draw->AddPolyline(std::array{ ImVec2(center.x - size * 0.3f, center.y), ImVec2(center.x - size * 0.08f, center.y + size * 0.24f),
                ImVec2(center.x + size * 0.32f, center.y - size * 0.24f) }.data(), 3, ImGui::GetColorU32(color), 0, thickness);
            break;
        case 0:
        {
            const float angle = float(ImGui::GetTime()) * 6.0f;
            draw->PathArcTo(center, size * 0.32f, angle, angle + 4.2f, 16);
            draw->PathStroke(ImGui::GetColorU32(kTealLight), 0, thickness);
            break;
        }
        case -1:
            color = kError;
            draw->AddLine(ImVec2(center.x - size * 0.26f, center.y - size * 0.26f), ImVec2(center.x + size * 0.26f, center.y + size * 0.26f),
                ImGui::GetColorU32(color), thickness);
            draw->AddLine(ImVec2(center.x + size * 0.26f, center.y - size * 0.26f), ImVec2(center.x - size * 0.26f, center.y + size * 0.26f),
                ImGui::GetColorU32(color), thickness);
            break;
        case 3:
            draw->AddCircle(center, size * 0.22f, ImGui::GetColorU32(kTextDim), 16, thickness * 0.8f);
            break;
        default:
            color = kFlameLight;
            draw->AddLine(ImVec2(center.x, center.y - size * 0.34f), ImVec2(center.x, center.y + size * 0.1f), ImGui::GetColorU32(color), thickness);
            draw->AddCircleFilled(ImVec2(center.x, center.y + size * 0.3f), thickness * 0.7f, ImGui::GetColorU32(color));
            break;
        }
        ImGui::Dummy(ImVec2(size, size));
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, state == 1 || state == 0 ? kText : color);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        if (!tooltip.empty())
            ImGui::SetItemTooltip("%s", tooltip.c_str());
    }

    bool App::PrimaryButton(const char* label, const ImVec2& size, bool enabled)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, kTealDark);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kTeal);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, kTealLight);
        ImGui::PushStyleColor(ImGuiCol_Text, enabled ? Rgb(0xFFFFFF) : kTextDim);
        ImGui::BeginDisabled(!enabled);
        const bool pressed = ImGui::Button(label, size);
        ImGui::EndDisabled();
        ImGui::PopStyleColor(4);
        return pressed;
    }

    void App::PickFolder(std::string* target, const std::string& current)
    {
        {
            std::lock_guard lock(m_dialogMutex);
            m_dialogTarget = target;
        }
        const std::string location = current.empty() ? std::string() : PathString(ExistingAncestor(StringPath(current)));
        SDL_ShowOpenFolderDialog([](void* userdata, const char* const* files, int)
        {
            auto* app = static_cast<App*>(userdata);
            if (files == nullptr)
            {
                // No dialog on this system (Linux: no portal and no zenity): the path is typed in.
                SDL_Log("folder dialog: %s", SDL_GetError());
                return;
            }
            if (files[0] != nullptr)
            {
                std::lock_guard lock(app->m_dialogMutex);
                app->m_dialogResult = std::string(files[0]);
            }
        }, this, m_window, location.empty() ? nullptr : location.c_str(), false);
    }

    void App::OpenFolder(const fs::path& path)
    {
        // A file URL: each byte outside the unreserved set is percent-encoded (UTF-8 paths).
        std::string url = "file://";
        std::string text = PathString(fs::absolute(path));
#ifdef _WIN32
        for (char& c : text)
            c = c == '\\' ? '/' : c;
        url += "/";
#endif
        for (unsigned char c : text)
        {
            if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~' || c == ':')
                url += char(c);
            else
            {
                char escaped[4];
                snprintf(escaped, sizeof(escaped), "%%%02X", c);
                url += escaped;
            }
        }
        if (!SDL_OpenURL(url.c_str()))
            SDL_Log("open %s: %s", url.c_str(), SDL_GetError());
    }

    void App::UnpackingScreen()
    {
        StatusLine(0, "Unpacking the builder (only on its first start)");
    }

    void App::SetupScreen()
    {
        m_gameCheck.Request(m_gameFiles);
        m_spaceCheck.Request(m_output);
        // Free space changes while the window is open.
        if (std::chrono::steady_clock::now() - m_spaceTime > std::chrono::seconds(3))
        {
            m_spaceCheck.Refresh();
            m_spaceTime = std::chrono::steady_clock::now();
        }
        const auto& game = m_gameCheck.Get();
        const auto& space = m_spaceCheck.Get();
        const ImGuiStyle& style = ImGui::GetStyle();

        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextWrapped("Builds reliberty for this computer from your copy of Grand Theft Auto IV for Xbox 360.");
        ImGui::PopStyleColor();
        ImGui::Spacing();

        // Label, path and Browse in one row; both labels in a column of the same width.
        const float labelWidth = std::max(ImGui::CalcTextSize("Game files").x, ImGui::CalcTextSize("Install to").x) + style.ItemSpacing.x * 2;
        const float browseWidth = ImGui::CalcTextSize("Browse…").x + style.FramePadding.x * 2;
        auto folderRow = [&](const char* label, std::string* value, const char* hint)
        {
            ImGui::PushID(label);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(label);
            ImGui::SameLine(labelWidth + style.WindowPadding.x);
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - browseWidth - style.ItemSpacing.x);
            ImGui::InputTextWithHint("##path", hint, value);
            ImGui::SameLine();
            if (ImGui::Button("Browse…"))
                PickFolder(value, *value);
            ImGui::PopID();
        };
        folderRow("Game files", &m_gameFiles, "The game disc's contents: default.xex, common.rpf, …");
        folderRow("Install to", &m_output, "The folder to play from");

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("The game files in the install folder:");
        ImGui::SameLine();
        auto toggle = [&](const char* label, Builder::GameFilesMode mode, const char* tooltip)
        {
            const bool selected = m_mode == mode;
            ImGui::PushStyleColor(ImGuiCol_Button, selected ? kTealDark : Rgb(0x1F3F4A));
            ImGui::PushStyleColor(ImGuiCol_Text, selected ? Rgb(0xFFFFFF) : kTextDim);
            if (ImGui::Button(label, ImVec2(ImGui::GetFontSize() * 4, 0)))
                m_mode = mode;
            ImGui::PopStyleColor(2);
            ImGui::SetItemTooltip("%s", tooltip);
        };
        toggle("Copy", Builder::GameFilesMode::Copy, game && game->ok ? ("A copy of the game files (" + FormatSize(game->size) + ")").c_str()
                                                                       : "A copy of the game files");
        ImGui::SameLine(0, style.ItemSpacing.x * 0.5f);
        toggle("Link", Builder::GameFilesMode::Link, "A link to the game files, which stay where they are");

        // The compile threads and Build, then every check in one box. Both at the bottom of a
        // window taller than the form (the box's height is the last frame's).
        const ImVec2 buttonSize(ImGui::GetFontSize() * 7, ImGui::GetFrameHeight() * 1.3f);
        const float bottomHeight = buttonSize.y + style.ItemSpacing.y + m_checksHeight;
        m_setupHeight = ImGui::GetCursorPosY() + style.ItemSpacing.y + bottomHeight + style.WindowPadding.y + ImGui::GetFontSize() * 0.75f;
        const float bottom = ImGui::GetWindowContentRegionMax().y - bottomHeight;
        ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY() + style.ItemSpacing.y, bottom));

        const int threads = SDL_GetNumLogicalCPUCores();
        const std::string jobsLabel = m_jobs == 0 ? "auto compile threads"
            : m_jobs == 1 ? "1 compile thread" : std::to_string(m_jobs) + " compile threads";
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (buttonSize.y - ImGui::GetFrameHeight()) * 0.5f);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
        ImGui::SliderInt("##jobs", &m_jobs, 0, threads, jobsLabel.c_str(), ImGuiSliderFlags_NoInput);
        ImGui::SetItemTooltip("Compiles at a time. auto: %u here (processor threads - 1, limited by memory)", Builder::DefaultJobs());
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - buttonSize.x);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - (buttonSize.y - ImGui::GetFrameHeight()) * 0.5f);

        const uint64_t copySize = m_mode == Builder::GameFilesMode::Copy && game && game->ok ? game->size : 0;
        const uint64_t needed = Builder::kBuildSpace + copySize;
        const bool spaceOk = space && space->known && space->available >= needed;
        const bool ready = game && game->ok && !m_output.empty() && spaceOk;
        if (PrimaryButton("Build", buttonSize, ready) || (m_startNow && ready))
        {
            m_startNow = false;
            StartBuild();
        }

        const float checksTop = ImGui::GetCursorPosY();
        ImGui::BeginChild("checks", ImVec2(-1, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
        const char* gameText = "Supported version of Grand Theft Auto IV for Xbox 360";
        if (m_gameFiles.empty())
            StatusLine(3, gameText, "Copy the contents of your game disc to a folder and choose it above.");
        else if (!game)
            StatusLine(0, gameText);
        else
            StatusLine(game->ok ? 1 : -1, gameText, game->message);

        if (m_output.empty() || !space || !space->known)
            StatusLine(m_output.empty() ? 3 : 0, "Free space in the install folder");
        else
            StatusLine(spaceOk ? 1 : -1, FormatSize(space->available) + " free, " + FormatSize(needed) + " needed",
                "3 GB for the build" + std::string(copySize != 0 ? ", the rest for the copied game files" : ""));
        if (space && space->existingBuild)
            StatusLine(2, std::string("Existing ") + kGameExe + " will be replaced");
        else if (space && space->otherFiles)
            StatusLine(2, "The install folder has other files in it");

        std::string computer = CpuName() + ", " + std::to_string(threads) + " threads, " + FormatSize(Builder::PhysicalMemory()) + " RAM, ";
        if (!m_vulkan)
            StatusLine(0, computer + "looking for a GPU…");
        else
            StatusLine(m_vulkan->ok ? 1 : 2, computer + m_vulkan->text,
                m_vulkan->ok ? std::string() : "The game needs a GPU with Vulkan 1.2: install or update the graphics driver.");

        if (!m_notice.empty())
            StatusLine(2, m_notice);
        ImGui::EndChild();
        m_checksHeight = ImGui::GetCursorPosY() - checksTop - style.ItemSpacing.y;
    }

    void App::StartBuild()
    {
        SaveSettings();
        m_notice.clear();
        m_error.clear();
        m_log.clear();
        m_progress = {};
        m_cancel = false;
        m_workerDone = false;
        m_screen = Screen::Building;
        m_buildStart = std::chrono::steady_clock::now();

        Builder::Options options;
        options.bundle = m_bundle;
        options.gameFiles = StringPath(m_gameFiles);
        options.output = StringPath(m_output);
        options.gameFilesMode = m_mode;
        options.jobs = unsigned(std::max(0, m_jobs));
        options.cancel = &m_cancel;
        m_builtOutput = options.output;
        m_worker = std::thread([this, options]()
        {
            std::string error = Builder::Build(options, [this](const Builder::Progress& progress)
            {
                std::lock_guard lock(m_progressMutex);
                if (progress.step != m_progress.step || (progress.id == Builder::Step::Compile && progress.done != 0))
                {
                    std::string line = progress.step;
                    if (progress.total != 0 && progress.id == Builder::Step::Compile && progress.done != 0)
                        line = "[" + std::to_string(progress.done) + "/" + std::to_string(progress.total) + "] " + progress.detail;
                    m_log.push_back(line);
                    if (m_log.size() > 400)
                        m_log.pop_front();
                }
                m_progress = progress;
            });
            std::lock_guard lock(m_progressMutex);
            m_error = std::move(error);
            m_workerDone = true;
        });
    }

    void App::FinishBuild()
    {
        m_worker.join();
        m_workerDone = false;
        m_buildSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_buildStart).count();
        if (m_error.empty())
            m_screen = Screen::Finished;
        else if (m_error == Builder::kCancelled)
        {
            m_screen = Screen::Setup;
            m_notice = "The build was cancelled. Build again to continue where it stopped.";
        }
        else
            m_screen = Screen::Failed;
        m_spaceCheck.Refresh();
    }

    void App::BuildingScreen()
    {
        Builder::Progress progress;
        std::deque<std::string> log;
        {
            std::lock_guard lock(m_progressMutex);
            progress = m_progress;
            log = m_log;
        }
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_buildStart).count();

        // The overall bar: finished steps by their usual share of the time, the running one by
        // its own progress. Copying the game files (~7 GB) takes as long as the rest or longer.
        float total = 0, done = 0;
        for (const StepInfo& step : kSteps)
        {
            const float weight = step.id == Builder::Step::PlaceGameFiles && m_mode == Builder::GameFilesMode::Copy ? 60 : step.weight;
            total += weight;
            if (int(step.id) < int(progress.id))
                done += weight;
            else if (step.id == progress.id && progress.total != 0)
                done += weight * float(progress.done) / float(progress.total);
        }
        ImGui::TextUnformatted(m_cancel ? "Cancelling…" : "Building…");
        ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize("00:00").x);
        ImGui::TextDisabled("%s", FormatTime(elapsed).c_str());
        ImGui::ProgressBar(done / total, ImVec2(-1, ImGui::GetFontSize() * 0.6f), "");
        ImGui::Spacing();

        for (const StepInfo& step : kSteps)
        {
            std::string label = step.label;
            if (step.id == Builder::Step::PlaceGameFiles)
                label = m_mode == Builder::GameFilesMode::Copy ? "Copy the game files" : "Link the game files";
            if (int(step.id) < int(progress.id))
                StatusLine(1, label);
            else if (step.id == progress.id)
            {
                if (progress.total != 0)
                {
                    const char* unit = step.id == Builder::Step::PlaceGameFiles ? " MB" : "";
                    label += "   " + std::to_string(progress.done) + unit + " / " + std::to_string(progress.total) + unit;
                }
                StatusLine(0, label);
            }
            else
            {
                ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
                ImGui::Dummy(ImVec2(ImGui::GetFontSize(), ImGui::GetFontSize()));
                ImGui::SameLine();
                ImGui::TextUnformatted(label.c_str());
                ImGui::PopStyleColor();
            }
        }

        ImGui::Spacing();
        const ImVec2 buttonSize(ImGui::GetFontSize() * 7, ImGui::GetFrameHeight() * 1.3f);
        const float logHeight = ImGui::GetContentRegionAvail().y - buttonSize.y - ImGui::GetStyle().ItemSpacing.y * 2;
        if (logHeight > ImGui::GetFontSize() * 2)
        {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ImGui::GetFontSize() * 0.8f, ImGui::GetFontSize() * 0.5f));
            ImGui::BeginChild("log", ImVec2(-1, logHeight), ImGuiChildFlags_AlwaysUseWindowPadding);
            ImGui::PopStyleVar();
            ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
            for (const auto& line : log)
                ImGui::TextUnformatted(line.c_str());
            ImGui::PopStyleColor();
            ImGui::SetScrollHereY(1.0f);
            ImGui::EndChild();
        }

        const float bottom = ImGui::GetWindowContentRegionMax().y - buttonSize.y;
        if (ImGui::GetCursorPosY() < bottom)
            ImGui::SetCursorPosY(bottom);
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - buttonSize.x);
        ImGui::BeginDisabled(m_cancel);
        if (ImGui::Button("Cancel", buttonSize))
            m_cancel = true;
        ImGui::EndDisabled();
    }

    void App::FinishedScreen()
    {
        ImGui::PushFont(m_titleFont);
        StatusLine(1, "reliberty is ready");
        ImGui::PopFont();
        ImGui::TextDisabled("Built in %s.", FormatTime(m_buildSeconds).c_str());
        ImGui::Spacing();
        ImGui::TextUnformatted("Installed in");
        ImGui::PushStyleColor(ImGuiCol_Text, kTealLight);
        ImGui::TextWrapped("%s", PathString(fs::absolute(m_builtOutput)).c_str());
        ImGui::PopStyleColor();
        ImGui::TextWrapped("Start %s there to play, or press Play.", kGameExe);

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_ChildBg, Rgb(0x3A2414));
        ImGui::BeginChild("warning", ImVec2(-1, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
        StatusLine(2, "Do not share this folder. It contains code recompiled from your copy of the game.");
        ImGui::EndChild();
        ImGui::PopStyleColor();

        const ImVec2 buttonSize(ImGui::GetFontSize() * 7, ImGui::GetFrameHeight() * 1.3f);
        const float spacing = ImGui::GetStyle().ItemSpacing.x;
        const float bottom = ImGui::GetWindowContentRegionMax().y - buttonSize.y;
        if (ImGui::GetCursorPosY() < bottom)
            ImGui::SetCursorPosY(bottom);
        if (ImGui::Button("Back", buttonSize))
            m_screen = Screen::Setup;
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - buttonSize.x * 2 - spacing);
        if (ImGui::Button("Open folder", buttonSize))
            OpenFolder(m_builtOutput);
        ImGui::SameLine();
        if (PrimaryButton("Play", buttonSize))
        {
            const fs::path exe = fs::absolute(m_builtOutput) / kGameExe;
            if (Builder::StartDetached(exe, exe.parent_path()))
                m_quit = true;
            else
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "reliberty builder", ("Could not start " + PathString(exe)).c_str(), m_window);
        }
    }

    void App::FailedScreen()
    {
        ImGui::PushFont(m_titleFont);
        StatusLine(-1, "The build failed");
        ImGui::PopFont();
        ImGui::Spacing();
        const ImVec2 buttonSize(ImGui::GetFontSize() * 7, ImGui::GetFrameHeight() * 1.3f);
        const float height = ImGui::GetContentRegionAvail().y - buttonSize.y - ImGui::GetStyle().ItemSpacing.y * 2;
        ImGui::InputTextMultiline("##error", &m_error, ImVec2(-1, height), ImGuiInputTextFlags_ReadOnly);

        const float spacing = ImGui::GetStyle().ItemSpacing.x;
        const float bottom = ImGui::GetWindowContentRegionMax().y - buttonSize.y;
        if (ImGui::GetCursorPosY() < bottom)
            ImGui::SetCursorPosY(bottom);
        if (ImGui::Button("Back", buttonSize))
            m_screen = Screen::Setup;
        const fs::path logs = m_builtOutput / ".reliberty-build" / "logs";
        std::error_code ec;
        if (fs::is_directory(logs, ec))
        {
            ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - buttonSize.x * 2 - spacing);
            if (ImGui::Button("Open logs", buttonSize))
                OpenFolder(logs);
            ImGui::SameLine();
        }
        else
            ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - buttonSize.x);
        if (ImGui::Button("Copy error", buttonSize))
            SDL_SetClipboardText(m_error.c_str());
    }

    // Test mode (--screenshots): a PNG when the screen changes and every 5 s, then quit once
    // the build has ended.
    void App::Screenshot()
    {
        if (m_screenshots.empty())
            return;
        const auto now = std::chrono::steady_clock::now();
        // A button may have changed m_screen after the frame was drawn.
        const Screen screen = m_drawnScreen;
        if (screen != m_screenshotScreen)
        {
            m_screenshotScreen = screen;
            m_screenshotChanged = m_frame;
            m_screenshotTaken = false;
        }
        // Once the screen has settled: some frames after the change, with the checks done.
        const bool settled = m_frame >= m_screenshotChanged + 20 &&
            (screen != Screen::Setup || (!m_gameCheck.Busy() && !m_spaceCheck.Busy() && m_vulkan));
        const bool first = settled && !m_screenshotTaken;
        const bool periodic = screen == Screen::Building && now - m_screenshotTime > std::chrono::seconds(5);
        if (!first && !periodic)
            return;
        m_screenshotTaken = true;
        m_screenshotTime = now;
        SDL_Surface* surface = SDL_RenderReadPixels(m_renderer, nullptr);
        if (surface == nullptr)
            return;
        static const char* names[] = { "unpacking", "setup", "building", "finished", "failed" };
        std::error_code ec;
        fs::create_directories(m_screenshots, ec);
        char name[64];
        snprintf(name, sizeof(name), "%03d-%s.png", m_screenshotIndex++, names[int(screen)]);
        SDL_SavePNG(surface, PathString(m_screenshots / name).c_str());
        SDL_DestroySurface(surface);
        // Done: the build ended, or only the form was wanted.
        if (first && (screen == Screen::Finished || screen == Screen::Failed || (screen == Screen::Setup && !m_startNow)))
            m_quitFrame = m_frame + 1;
    }
}

int main(int argc, char** argv)
{
    SDL_SetMainReady();
    App app;
    const bool ok = app.Init(argc, argv);
    if (ok)
        app.Run();
    app.Shutdown();
    return ok ? 0 : 1;
}
