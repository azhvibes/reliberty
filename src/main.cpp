#include <cstdio>
#include <stdafx.h>
#ifdef __x86_64__
#include <cpuid.h>
#endif
#include <cpu/guest_thread.h>
#include <xex.h>
#include <apu/xma_hw.h>
#include <gpu/video.h>
#include <kernel/function.h>
#include <kernel/memory.h>
#include <kernel/heap.h>
#include <kernel/xam.h>
#include <kernel/io/file_system.h>
#include <file.h>
#include <vector>
#include <image.h>
#include <apu/audio.h>
#include <hid/hid.h>
#include <user/config.h>
#include <user/paths.h>
#include <user/registry.h>
#include <kernel/xdbf.h>
#include <os/logger.h>
#include <os/file_writer.h>
#include <os/process.h>
#include <os/registry.h>
#include <ui/game_window.h>
#include <ui/settings_host.h>
#include <preload_executable.h>
#include <iostream>
#include <app.h>

#ifdef _WIN32
#include <timeapi.h>
#endif

const size_t XMAIOBegin = 0x7FEA0000;
const size_t XMAIOEnd = XMAIOBegin + 0x0000FFFF;

Memory g_memory;
Heap g_userHeap;
XDBFWrapper g_xdbfWrapper;
std::unordered_map<uint16_t, GuestTexture*> g_xdbfTextureCache;

void HostStartup()
{
#ifdef _WIN32
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif

    hid::Init();
}

// Forward declaration from imports.cpp
void InitKernelMainThread();

// Name inspired from nt's entry point
void KiSystemStartup()
{
    // Initialize main thread ID for SDL event safety
    InitKernelMainThread();
    
    if (g_memory.base == nullptr)
    {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, GameWindow::GetTitle(), Localise("System_MemoryAllocationFailed").c_str(), GameWindow::s_pWindow);
        os::file_writer::Flush();
        std::_Exit(1);
    }

    g_userHeap.Init();

    const auto gameContent = XamMakeContent(XCONTENTTYPE_RESERVED, "Game");
    const std::string gamePath = (const char*)GetGameFilesPath().u8string().c_str();

    BuildPathCache(gamePath);

    XamRegisterContent(gameContent, gamePath);

    const auto saveFilePath = GetSaveFilePath();
    if (std::filesystem::exists(saveFilePath))
    {
        std::u8string savePathU8 = saveFilePath.parent_path().u8string();
        XamRegisterContent(XamMakeContent(XCONTENTTYPE_SAVEDATA, "GTA4SaveData.bin"), (const char*)(savePathU8.c_str()));
    }

    XamRegisterSaveContent();

    // Mount game
    XamContentCreateEx(0, "game", &gameContent, OPEN_EXISTING, nullptr, nullptr, 0, 0, nullptr);

    // OS mounts game data to D:
    XamContentCreateEx(0, "D", &gameContent, OPEN_EXISTING, nullptr, nullptr, 0, 0, nullptr);

    // "common:", "platform:" and "audio:" roots. The game reads its data from the RPF archives
    // (kernel/imports.cpp); these roots point at an "extracted" folder that a game copy does not
    // have, as upstream's installer used to unpack the archives there. Kept as they were until
    // the file system fallbacks that use them are cleaned up.
    const std::string commonPath = (const char*)(GetGameFilesPath() / "extracted" / "common").u8string().c_str();
    const std::string platformPath = (const char*)(GetGameFilesPath() / "extracted" / "xbox360").u8string().c_str();
    const std::string audioPath = (const char*)(GetGameFilesPath() / "extracted" / "audio").u8string().c_str();
    
    // Register main root paths
    XamRootCreate("common", commonPath);
    XamRootCreate("platform", platformPath);
    XamRootCreate("audio", audioPath);
    
    // Also register alternate names the game might use
    XamRootCreate("xbox360", platformPath);  // Some code uses xbox360: instead of platform:
    
    LOGF_IMPL(Utility, "Main", "Registered common: -> {}", commonPath);
    LOGF_IMPL(Utility, "Main", "Registered platform: -> {}", platformPath);
    LOGF_IMPL(Utility, "Main", "Registered audio: -> {}", audioPath);

    std::error_code ec;
    for (auto& file : std::filesystem::directory_iterator(GetGameFilesPath() / "dlc", ec))
    {
        if (file.is_directory())
        {
            std::u8string fileNameU8 = file.path().filename().u8string();
            std::u8string filePathU8 = file.path().u8string();
            XamRegisterContent(XamMakeContent(XCONTENTTYPE_DLC, (const char*)(fileNameU8.c_str())), (const char*)(filePathU8.c_str()));
        }
    }

    XAudioInitializeSystem();
}

extern std::unordered_map<size_t, const char*> XboxKernelExports;
extern std::unordered_map<size_t, const char*> XamExports;

// KeTimeStampBundle must tick like the real kernel's (it is read directly by game code).
static uint32_t g_timeStampBundle = 0;

static void TimeStampThread()
{
    using namespace std::chrono;
    const auto start = steady_clock::now();
    while (true)
    {
        const auto now = steady_clock::now();
        const uint64_t interruptTime = uint64_t(duration_cast<nanoseconds>(now - start).count() / 100);
        const uint64_t systemTime = uint64_t(duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count() / 100) + 116444736000000000ull;
        const uint32_t tickCount = uint32_t(duration_cast<milliseconds>(now - start).count());
        auto* bundle = static_cast<uint8_t*>(g_memory.Translate(g_timeStampBundle));
        *reinterpret_cast<uint64_t*>(bundle + 0) = ByteSwap(interruptTime);
        *reinterpret_cast<uint64_t*>(bundle + 8) = ByteSwap(systemTime);
        *reinterpret_cast<uint32_t*>(bundle + 16) = ByteSwap(tickCount);
        std::this_thread::sleep_for(milliseconds(1));
    }
}

// The XEX loader leaves variable imports and import address table (IAT) entries unresolved:
// they still hold the (byte swapped) import records. Patch them like the Xbox loader does:
// IAT entries point to their function thunk, variables point to kernel-owned storage.
static void ResolveImports(const uint8_t* xex)
{
    auto* imports = reinterpret_cast<const Xex2ImportHeader*>(getOptHeaderPtr(xex, XEX_HEADER_IMPORT_LIBRARIES));
    if (imports == nullptr)
        return;

    std::vector<const char*> libraries;
    const char* strings = reinterpret_cast<const char*>(imports + 1);
    for (size_t i = 0, offset = 0; i < imports->numImports; i++)
    {
        libraries.push_back(strings + offset);
        offset += ((strlen(strings + offset) + 1) + 3) & ~size_t(3);
    }

    auto guestWord = [](uint32_t address) -> uint32_t { return ByteSwap(*static_cast<uint32_t*>(g_memory.Translate(address))); };
    auto isThunk = [&](uint32_t address) { return guestWord(address) == 0x60000000 && guestWord(address + 12) == 0x4E800020; };
    auto allocate = [](uint32_t size) {
        void* p = g_userHeap.Alloc(size);
        memset(p, 0, size);
        return g_memory.MapVirtual(p);
    };

    uint32_t resolvedIat = 0, resolvedVariables = 0;
    auto* library = reinterpret_cast<const Xex2ImportLibrary*>(reinterpret_cast<const uint8_t*>(imports) + sizeof(Xex2ImportHeader) + imports->sizeOfStringTable);
    for (size_t i = 0; i < libraries.size(); i++)
    {
        const bool isKernel = strcmp(libraries[i], "xboxkrnl.exe") == 0;
        const auto& names = isKernel ? XboxKernelExports : XamExports;
        auto* descriptors = reinterpret_cast<const Xex2ImportDescriptor*>(library + 1);

        for (size_t im = 0; im < library->numberOfImports; im++)
        {
            const uint32_t slot = descriptors[im].firstThunk;
            if (isThunk(slot))
                continue; // a function thunk (already replaced by the image parser)

            // Unresolved record, stored host-endian by the image parser: type << 24 | ordinal.
            const uint32_t record = *static_cast<uint32_t*>(g_memory.Translate(slot));
            const uint32_t ordinal = record & 0xFFFF;

            if (im + 1 < library->numberOfImports && isThunk(descriptors[im + 1].firstThunk))
            {
                *static_cast<uint32_t*>(g_memory.Translate(slot)) = ByteSwap(uint32_t(descriptors[im + 1].firstThunk));
                ++resolvedIat;
                continue;
            }

            auto nameIt = names.find(ordinal);
            const std::string_view name = nameIt != names.end() ? nameIt->second : "";
            uint32_t variable = 0;

            if (name == "__imp__VdHSIOCalibrationLock")
            {
                variable = allocate(0x20);
                auto* cs = static_cast<uint8_t*>(g_memory.Translate(variable));
                cs[0] = 1;                                                   // Header.Type
                *reinterpret_cast<uint32_t*>(cs + 0x10) = ByteSwap(uint32_t(-1)); // LockCount
            }
            else if (name == "__imp__KeTimeStampBundle")
            {
                variable = g_timeStampBundle = allocate(0x20);
                std::thread(TimeStampThread).detach();
            }
            else if (name == "__imp__VdGpuClockInMHz")
            {
                variable = allocate(4);
                *static_cast<uint32_t*>(g_memory.Translate(variable)) = ByteSwap(500u);
            }
            else if (name == "__imp__XboxKrnlVersion")
            {
                variable = allocate(8);
                auto* v = static_cast<uint16_t*>(g_memory.Translate(variable));
                v[0] = ByteSwap(uint16_t(2)); v[1] = 0; v[2] = ByteSwap(uint16_t(17559)); v[3] = 0;
            }
            else if (name == "__imp__ExLoadedCommandLine")
            {
                variable = allocate(0x100);
                strcpy(static_cast<char*>(g_memory.Translate(variable)), "\"default.xex\"");
            }
            else
            {
                // XexExecutableModuleHandle, KeDebugMonitorData, object types, VdGlobalDevice, ...
                variable = allocate(0x200);
            }

            *static_cast<uint32_t*>(g_memory.Translate(slot)) = ByteSwap(variable);
            ++resolvedVariables;
            LOGF_IMPL(Utility, "LdrLoadModule", "variable import {} ({}:{}) at 0x{:08X} -> 0x{:08X}",
                name.empty() ? "?" : name, libraries[i], ordinal, slot, variable);
        }

        library = reinterpret_cast<const Xex2ImportLibrary*>(reinterpret_cast<const uint8_t*>(library + 1) + library->numberOfImports * sizeof(Xex2ImportDescriptor));
    }

    LOGF_IMPL(Utility, "LdrLoadModule", "resolved {} import address table entries and {} variables", resolvedIat, resolvedVariables);
}

// The loaded executable image in guest memory (the RPF key is read from it, kernel/imports.cpp).
uint32_t g_executableImageBase = 0, g_executableImageSize = 0;
uint32_t g_titleId = 0;

uint32_t LdrLoadModule(const std::filesystem::path &path)
{
    const auto loadResult = LoadFile(path);
    if (loadResult.empty())
    {
        assert("Failed to load module" && false);
        return 0;
    }

    const auto image = Image::ParseImage(loadResult.data(), loadResult.size());

    // Static TLS: size and initial data template for every guest thread.
    struct Xex2TlsInfo
    {
        be<uint32_t> slotCount;
        be<uint32_t> rawDataAddress;
        be<uint32_t> dataSize;
        be<uint32_t> rawDataSize;
    };
    if (auto* tls = reinterpret_cast<const Xex2TlsInfo*>(getOptHeaderPtr(loadResult.data(), XEX_HEADER_TLS_INFO)))
    {
        g_guestTlsDataSize = tls->dataSize;
        g_guestTlsRawAddress = tls->rawDataAddress;
        g_guestTlsRawSize = tls->rawDataSize;
        LOGF_IMPL(Utility, "LdrLoadModule", "TLS: slots={} data=0x{:X} raw=0x{:08X}+0x{:X}",
            uint32_t(tls->slotCount), g_guestTlsDataSize, g_guestTlsRawAddress, g_guestTlsRawSize);
    }

    // Execution ID: media ID, version, base version, title ID.
    constexpr uint32_t kExecutionInfo = 0x00040006;
    if (auto* execution = reinterpret_cast<const be<uint32_t>*>(getOptHeaderPtr(loadResult.data(), kExecutionInfo)))
        g_titleId = execution[3];
    LOGF_IMPL(Utility, "LdrLoadModule", "title {:08X}, image 0x{:08X}+0x{:X}", g_titleId, uint32_t(image.base), uint32_t(image.size));

    memcpy(g_memory.Translate(image.base), image.data.get(), image.size);
    g_executableImageBase = image.base;
    g_executableImageSize = image.size;
    ResolveImports(loadResult.data());
    XmaHw::Initialize(); // publishes the XMA context array before the game reads it
    g_xdbfWrapper = XDBFWrapper(static_cast<uint8_t*>(g_memory.Translate(image.resource_offset)), image.resource_size);

    return image.entry_point;
}

#ifdef _WIN32
static void InvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int line, uintptr_t)
{
    char buffer[64];
    const int length = snprintf(buffer, sizeof(buffer), "[crt] invalid parameter line %u\n", line);
    DWORD written = 0;
    if (length > 0)
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), buffer, (DWORD)length, &written, nullptr);
}

static void BootMark(const char* text)
{
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, (DWORD)strlen(text), &written, nullptr);
}
#endif

#ifdef __x86_64__
__attribute__((constructor(101), target("no-avx,no-avx2"), noinline))
void init()
{
#ifdef _WIN32
    _set_invalid_parameter_handler(InvalidParameter);
    setvbuf(stderr, nullptr, _IONBF, 0);
    setvbuf(stdout, nullptr, _IONBF, 0);
    BootMark("[boot] init\n");
#endif
    uint32_t eax, ebx, ecx, edx;

    // Execute CPUID for processor info and feature bits.
    __get_cpuid(1, &eax, &ebx, &ecx, &edx);

    // Check for AVX support.
    if ((ecx & (1 << 28)) == 0)
    {
        printf("[*] CPU does not support the AVX instruction set.\n");

#ifdef _WIN32
        MessageBoxA(nullptr, "Your CPU does not meet the minimum system requirements.", "reliberty", MB_ICONERROR);
#endif

        std::_Exit(1);
    }
}
#endif

#if defined(__linux__) && defined(__aarch64__)
#include <csignal>
#include <execinfo.h>
#include <ucontext.h>
#include <link.h>
#include <dlfcn.h>

// Crash reporter: the core dumps on the device are truncated (4 GB guest mapping), so write
// everything needed to diagnose a crash to the log instead.
static void CrashSignalHandler(int sig, siginfo_t* info, void* ucontextPtr)
{
    auto* uc = static_cast<ucontext_t*>(ucontextPtr);
    const uintptr_t fault = reinterpret_cast<uintptr_t>(info->si_addr);
    const uintptr_t guestBase = reinterpret_cast<uintptr_t>(g_memory.base);

    os::file_writer::Flush(); // what led to the crash, before the lines below

    Dl_info dl{};
    dladdr(reinterpret_cast<void*>(&CrashSignalHandler), &dl);
    const uintptr_t imageBase = reinterpret_cast<uintptr_t>(dl.dli_fbase);

    fprintf(stdout, "\n[Crash] signal %d code %d fault=0x%lx", sig, info->si_code, (unsigned long)fault);
    if (fault >= guestBase && fault < guestBase + PPC_MEMORY_SIZE)
        fprintf(stdout, " (guest 0x%08lx)", (unsigned long)(fault - guestBase));
    fprintf(stdout, "\n[Crash] image base=0x%lx pc=0x%lx (offset 0x%lx) lr=0x%lx (offset 0x%lx) sp=0x%lx guestBase=0x%lx\n",
        (unsigned long)imageBase,
        (unsigned long)uc->uc_mcontext.pc, (unsigned long)(uc->uc_mcontext.pc - imageBase),
        (unsigned long)uc->uc_mcontext.regs[30], (unsigned long)(uc->uc_mcontext.regs[30] - imageBase),
        (unsigned long)uc->uc_mcontext.sp, (unsigned long)guestBase);
    for (int i = 0; i < 31; i++)
        fprintf(stdout, "x%-2d=%016lx%s", i, (unsigned long)uc->uc_mcontext.regs[i], (i % 4 == 3) ? "\n" : "  ");
    fprintf(stdout, "\n");

    if (auto* ctx = GetPPCContext())
    {
        // (ctr and the non-volatile registers are locals of the recompiled functions.)
        fprintf(stdout, "[Crash] guest: lr=0x%08x r1=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x r13=0x%08x\n",
            uint32_t(ctx->lr), ctx->r1.u32, ctx->r3.u32, ctx->r4.u32, ctx->r5.u32, ctx->r13.u32);
    }

    void* frames[48];
    const int count = backtrace(frames, 48);
    fprintf(stdout, "[Crash] backtrace (image offsets):");
    for (int i = 0; i < count; i++)
        fprintf(stdout, " 0x%lx", (unsigned long)(reinterpret_cast<uintptr_t>(frames[i]) - imageBase));
    fprintf(stdout, "\n");
    fflush(stdout);

    signal(sig, SIG_DFL);
    raise(sig);
}

static void InstallCrashHandler()
{
    static std::vector<uint8_t> s_altStack(1 << 16);
    stack_t ss{};
    ss.ss_sp = s_altStack.data();
    ss.ss_size = s_altStack.size();
    sigaltstack(&ss, nullptr);

    struct sigaction sa{};
    sa.sa_sigaction = CrashSignalHandler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int sig : { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGABRT })
        sigaction(sig, &sa, nullptr);
}
#else
static void InstallCrashHandler() {}
#endif

int main(int argc, char *argv[])
{
    fprintf(stderr, "[boot] main\n");
#ifdef _WIN32
    timeBeginPeriod(1);
#endif

    os::process::CheckConsole();

    if (!os::registry::Init())
        LOGN_WARNING("OS does not support registry.");

    os::logger::Init();
    InstallCrashHandler();

    PreloadContext preloadContext;
    preloadContext.PreloadExecutable();

    bool useDefaultWorkingDirectory = false;
    bool graphicsApiRetry = false;
    const char *sdlVideoDriver = nullptr;

    for (uint32_t i = 1; i < argc; i++)
    {
        useDefaultWorkingDirectory = useDefaultWorkingDirectory || (strcmp(argv[i], "--use-cwd") == 0);
        graphicsApiRetry = graphicsApiRetry || (strcmp(argv[i], "--graphics-api-retry") == 0);
        App::s_isSkipIntro = App::s_isSkipIntro || (strcmp(argv[i], "--skip-intro") == 0);

        if (strcmp(argv[i], "--sdl-video-driver") == 0)
        {
            if ((i + 1) < argc)
                sdlVideoDriver = argv[++i];
            else
                LOGN_WARNING("No argument was specified for --sdl-video-driver. Option will be ignored.");
        }
        else if (strcmp(argv[i], "--gamefiles") == 0)
        {
            if ((i + 1) < argc)
                SetGameFilesOverride(argv[++i]);
            else
                LOGN_WARNING("No argument was specified for --gamefiles. Option will be ignored.");
        }
        else if (strcmp(argv[i], "--episode") == 0)
        {
            // Episodes from Liberty City: starts this episode without the game's selection screen.
            const std::string_view episode = (i + 1) < argc ? argv[++i] : "";
            App::s_episode = episode == "tlad" || episode == "1" ? 1 : episode == "tbogt" || episode == "2" ? 2 : 0;
            if (App::s_episode == 0)
                LOGN_WARNING("--episode takes tlad (or 1) or tbogt (or 2). Option will be ignored.");
        }
    }

    if (!useDefaultWorkingDirectory)
    {
        // Set the current working directory to the executable's path.
        std::error_code ec;
        std::filesystem::current_path(os::process::GetExecutablePath().parent_path(), ec);
    }

    Config::Load();
    SettingsHost::Init(App::s_episode);
    App::s_isSkipIntro = App::s_isSkipIntro || Config::SkipIntro;

    // Turnip (Adreno): render directly to memory instead of binning into GMEM. The translated
    // frames have thousands of small draws (shadow casters) per render pass, which the binning
    // pass replays per tile; sysmem rendering cut GPU frame time from ~25 to ~21.5 ms outdoors on
    // an Adreno 740. Config::AdrenoGmemRendering (or an explicit TU_DEBUG) keeps the driver's choice.
    if (getenv("TU_DEBUG") == nullptr && !Config::AdrenoGmemRendering)
#ifdef _WIN32
        _putenv_s("TU_DEBUG", "sysmem");
#else
        setenv("TU_DEBUG", "sysmem", 0);
#endif

    if (Config::ShowConsole)
        os::process::ShowConsole();
    LOGN_WARNING("Host Startup");
    HostStartup();

    if (GetGameFilesPath().empty())
    {
        std::string text = std::string("Game files not found. This is reliberty for ") + g_game.title + " (" + g_game.id +
            "). It needs your copy of that game for the Xbox 360: the contents of the disc (default.xex, common.rpf, "
            "xbox360.rpf, audio.rpf, common/, xbox360/)";
        if (!GetGameFilesNotes().empty())
        {
            text += ".\n\nNot that game:\n";
            for (const auto& note : GetGameFilesNotes())
                text += "\n  " + note;
            text += "\n\nPut the right files";
        }
        text += " in one of these folders:\n";
        for (const auto& path : GetGameFilesSearchPaths())
            text += "\n  " + path.string();
        text += "\n\nOr start with --gamefiles <folder>.";
        fprintf(stderr, "%s\n", text.c_str());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "reliberty", text.c_str(), nullptr);
        os::file_writer::Flush();
        std::_Exit(1);
    }
    for (const auto& note : GetGameFilesNotes())
        LOGF_IMPL(Utility, "Main", "Game files not used: {}", note);
    LOGF_IMPL(Utility, "Main", "{} ({}). Game files: {}", g_game.title, g_game.id, GetGameFilesPath().string());

    const std::filesystem::path modulePath = GetGameFilesPath() / "default.xex";
    KiSystemStartup();

    uint32_t entry = LdrLoadModule(modulePath);

    if (!Video::CreateHostDevice(sdlVideoDriver, graphicsApiRetry))
    {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, GameWindow::GetTitle(), Localise("Video_BackendError").c_str(), GameWindow::s_pWindow);
        os::file_writer::Flush();
        std::_Exit(1);
    }
    LOGN_WARNING("Start Guest Thread");
    LOGN_WARNING(modulePath.string());
    Video::StartPipelinePrecompilation();

    GuestThread::Start({ entry, 0, 0, 0 });

    return 0;
}

GUEST_FUNCTION_STUB(__imp__vsprintf);
GUEST_FUNCTION_STUB(__imp___vsnprintf);
GUEST_FUNCTION_STUB(__imp__sprintf);
GUEST_FUNCTION_STUB(__imp___snprintf);
GUEST_FUNCTION_STUB(__imp___snwprintf);
GUEST_FUNCTION_STUB(__imp__vswprintf);
GUEST_FUNCTION_STUB(__imp___vscwprintf);
GUEST_FUNCTION_STUB(__imp__swprintf);
