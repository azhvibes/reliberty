#include "video.h"
#include "command_processor.h"
#include "display_sync.h"

#include "imgui/imgui_common.h"
#include <ui/cheats_menu.h>
#include <ui/imgui_menu.h>
#include <ui/menu_kit.h>
#include <ui/settings_menu.h>

#include <app.h>
#include <game_info.h>
#include <cpu/guest_thread.h>
#include <chrono>
#include <numbers>
#include <condition_variable>
#include <deque>
#include <cstdint>
#include <unordered_map>
#include <cstdio>
#include <cstdlib>
#include <decompressor.h>
#include <kernel/function.h>
#include <kernel/heap.h>
#include <hid/hid.h>
#include <kernel/memory.h>
#include <kernel/xdbf.h>
#include <plume_render_interface.h>
#include <plume_vulkan.h>
#include <shader/shader_cache.h>
#include <Liberty.h>
#include <ui/game_window.h>
#include <patches/aspect_ratio_patches.h>
#include <patches/gta4_bounds_store.h>
#include <patches/gta4_test_switches.h>
#include <reports/crash_report.h>
#include <user/config.h>
#include <user/paths.h>
#include <user/played_game.h>
#include <sdl_listener.h>
#include <xxHashMap.h>
#include <os/file_writer.h>
#include <os/process.h>

#if defined(ASYNC_PSO_DEBUG) || defined(PSO_CACHING)
#include <magic_enum/magic_enum.hpp>
#endif

#include "../../tools/XenosRecomp/XenosRecomp/shader_common.h"



#include "shader/hlsl/blend_color_alpha_ps.hlsl.spirv.h"
#include "shader/hlsl/xenos_debug_ps.hlsl.spirv.h"
#include "shader/hlsl/xenos_color_to_depth_ps.hlsl.spirv.h"
#include "shader/hlsl/xenos_color_to_stencil_ps.hlsl.spirv.h"
#include "shader/hlsl/xenos_depth_to_color_ps.hlsl.spirv.h"
#include "shader/hlsl/xenos_downsample_ps.hlsl.spirv.h"
#include "shader/hlsl/xenos_edge_codes_ps.hlsl.spirv.h"
#include "shader/hlsl/xenos_taa_ps.hlsl.spirv.h"
#include "shader/hlsl/xenos_taa_record_ps.hlsl.spirv.h"
#include "shader/hlsl/copy_vs.hlsl.spirv.h"
#include "shader/hlsl/copy_color_ps.hlsl.spirv.h"
#include "shader/hlsl/copy_depth_ps.hlsl.spirv.h"
#ifdef RELIBERTY_DEBUG_TOOLS
#include "renderdoc_app.h"
#ifndef _WIN32
#include <dlfcn.h>
#endif
#endif
#include "shader/hlsl/csd_filter_ps.hlsl.spirv.h"
#include "shader/hlsl/csd_no_tex_vs.hlsl.spirv.h"
#include "shader/hlsl/csd_vs.hlsl.spirv.h"
#include "shader/hlsl/gamma_correction_ps.hlsl.spirv.h"
#include "shader/hlsl/gaussian_blur_3x3.hlsl.spirv.h"
#include "shader/hlsl/gaussian_blur_5x5.hlsl.spirv.h"
#include "shader/hlsl/gaussian_blur_7x7.hlsl.spirv.h"
#include "shader/hlsl/gaussian_blur_9x9.hlsl.spirv.h"
#include "shader/hlsl/imgui_ps.hlsl.spirv.h"
#include "shader/hlsl/imgui_vs.hlsl.spirv.h"
#include "shader/hlsl/resolve_msaa_color_2x.hlsl.spirv.h"
#include "shader/hlsl/resolve_msaa_color_4x.hlsl.spirv.h"
#include "shader/hlsl/resolve_msaa_color_8x.hlsl.spirv.h"
#include "shader/hlsl/resolve_msaa_depth_2x.hlsl.spirv.h"
#include "shader/hlsl/resolve_msaa_depth_4x.hlsl.spirv.h"
#include "shader/hlsl/resolve_msaa_depth_8x.hlsl.spirv.h"

#ifdef _WIN32
extern "C"
{
    __declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
    __declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

namespace plume
{
#ifdef SDL_VULKAN_ENABLED
    extern std::unique_ptr<RenderInterface> CreateVulkanInterface(RenderWindow sdlWindow);
#else
    extern std::unique_ptr<RenderInterface> CreateVulkanInterface();
#endif

    static std::unique_ptr<RenderInterface> CreateVulkanInterfaceWrapper() {
#ifdef SDL_VULKAN_ENABLED
        return CreateVulkanInterface(GameWindow::s_renderWindow);
#else
        return CreateVulkanInterface();
#endif
    }
}

using namespace plume;

#pragma pack(push, 1)
struct PipelineState
{
    GuestShader* vertexShader = nullptr;
    GuestShader* pixelShader = nullptr;
    GuestVertexDeclaration* vertexDeclaration = nullptr;
    bool zEnable = true;
    bool zWriteEnable = true;
    bool stencilEnable = false;
    bool stencilTwoSided = false;
    RenderBlend srcBlend = RenderBlend::ONE;
    RenderBlend destBlend = RenderBlend::ZERO;
    RenderCullMode cullMode = RenderCullMode::NONE;
    RenderFrontFace frontFace = RenderFrontFace::CLOCKWISE;
    RenderComparisonFunction zFunc = RenderComparisonFunction::LESS;
    RenderComparisonFunction stencilFunc = RenderComparisonFunction::ALWAYS;
    RenderStencilOp stencilFail = RenderStencilOp::KEEP;
    RenderStencilOp stencilZFail = RenderStencilOp::KEEP;
    RenderStencilOp stencilPass = RenderStencilOp::KEEP;
    RenderComparisonFunction stencilFuncCCW = RenderComparisonFunction::ALWAYS;
    RenderStencilOp stencilFailCCW = RenderStencilOp::KEEP;
    RenderStencilOp stencilZFailCCW = RenderStencilOp::KEEP;
    RenderStencilOp stencilPassCCW = RenderStencilOp::KEEP;
    uint32_t stencilMask = 0xFFFFFFFF;
    uint32_t stencilWriteMask = 0xFFFFFFFF;
    uint32_t stencilRef = 0;
    // Back-face stencil reference/masks (Xenos keeps separate front/back RB_STENCILREFMASK registers).
    uint32_t stencilMaskBack = 0xFFFFFFFF;
    uint32_t stencilWriteMaskBack = 0xFFFFFFFF;
    uint32_t stencilRefBack = 0;
    bool alphaBlendEnable = false;
    RenderBlendOperation blendOp = RenderBlendOperation::ADD;
    float slopeScaledDepthBias = 0.0f;
    int32_t depthBias = 0;
    RenderBlend srcBlendAlpha = RenderBlend::ONE;
    RenderBlend destBlendAlpha = RenderBlend::ZERO;
    RenderBlendOperation blendOpAlpha = RenderBlendOperation::ADD;
    uint32_t colorWriteEnable = uint32_t(RenderColorWriteEnable::ALL);
    RenderPrimitiveTopology primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
    uint8_t vertexStrides[16]{};
    RenderFormat renderTargetFormat{};
    RenderFormat depthStencilFormat{};
    RenderSampleCounts sampleCount = RenderSampleCount::COUNT_1;
    bool enableAlphaToCoverage = false;
    uint32_t specConstants = 0;
    // Additional simultaneous render targets (Xenos MRT, RB_COLOR1..3_INFO).
    RenderFormat extraRenderTargetFormats[3]{};
    uint8_t extraColorWriteEnable[3]{};
    // Raw Xenos RB_BLENDCONTROL1..3 of the extra targets (0: same blend as RT0).
    uint32_t extraBlendControl[3]{};
    // Xenos PA_CL_CLIP_CNTL CLIP_DISABLE: geometry beyond the near/far planes is still drawn
    // (shadow casters behind the light's near plane); emulated with depth clamping.
    bool depthClamp = false;
};
#pragma pack(pop)

struct UploadAllocation
{
    const RenderBuffer* buffer;
    uint64_t offset;
    uint8_t* memory;
    uint64_t deviceAddress;
};

struct SharedConstants
{
    uint32_t texture2DIndices[16]{};
    uint32_t texture2DArrayIndices[16]{};
    uint32_t textureCubeIndices[16]{};
    uint32_t samplerIndices[16]{};
    uint32_t booleans{};
    uint32_t swappedTexcoords{};
    uint32_t swappedNormals{};
    uint32_t swappedBinormals{};
    uint32_t swappedTangents{};
    uint32_t swappedBlendWeights{};
    float halfPixelOffsetX{};
    float halfPixelOffsetY{};
    float clipPlane[4]{};
    bool clipPlaneEnabled{};
    float alphaThreshold{};
    uint32_t conditionalSurveyIndex{};
    uint32_t conditionalRenderingIndex{};
    // Xenos vertex texture fetch constants 16-19 (vertex shader samplers 0-3), offset 320.
    uint32_t vertexTexture2DIndices[4]{};
    uint32_t vertexTexture2DArrayIndices[4]{};
    uint32_t vertexTextureCubeIndices[4]{};
    uint32_t vertexSamplerIndices[4]{};
    // RB_COLOR_INFO exponent bias per render target as a scale (g_ColorExpBias, offset 384).
    float colorExpBias[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
    // 1 / internal resolution scale (g_PixelPositionScale, offset 400).
    float pixelPositionScale = 1.0f;
    // Sun shadow compares (g_ShadowFilter, offset 404; g_ShadowBias, offset 408): 0 the game's point
    // compares, 1 bilinear PCF, with this depth bias.
    uint32_t shadowFilter = 0;
    float shadowBias = 0.0f;
    // Turns the sun shadow kernel, radians (g_ShadowRotation, offset 412), see ShadowRotation.
    float shadowRotation = 0.0f;
    // Host texels per guest texel of the texture bound to each fetch constant (0-15 pixel, 16-19
    // vertex shader): the resolution scale for resolve textures, 1 for textures from memory.
    // Texture fetch offsets are in guest texels (g_FetchScale, offset 416).
    float fetchScale[20]{ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
    // Pixel shader interpolant shift in host pixels (g_InterpolantShift, offset 496): the part of
    // the guest half-pixel offset not applied to the geometry, -(scale - 1) / 2 (see ProcDraw).
    float interpolantShift[2]{};
};
static_assert(offsetof(SharedConstants, vertexTexture2DIndices) == 320);
static_assert(offsetof(SharedConstants, colorExpBias) == 384);
static_assert(offsetof(SharedConstants, pixelPositionScale) == 400);
static_assert(offsetof(SharedConstants, shadowFilter) == 404);
static_assert(offsetof(SharedConstants, shadowBias) == 408);
static_assert(offsetof(SharedConstants, shadowRotation) == 412);
static_assert(offsetof(SharedConstants, fetchScale) == 416);
static_assert(offsetof(SharedConstants, interpolantShift) == 496);

// Depth bias values here are only used when the render device has 
// dynamic depth bias capability enabled. Otherwise, they get unused
// and the values get assigned in the pipeline state instead.

static GuestSurface* g_renderTarget;
static GuestSurface* g_extraRenderTargets[3];
static GuestSurface* g_depthStencil;
static RenderFramebuffer* g_framebuffer;
// MRT framebuffers keyed by their attachments' texture pointers (cleared when render targets are
// recreated for a new resolution scale, see XenosBridge::ProcRescale).
static std::unordered_map<uint64_t, std::unique_ptr<RenderFramebuffer>> g_mrtFramebuffers;
static uint32_t g_renderFrameIndex = 0; // render thread frame count (debug logging)
#ifdef RELIBERTY_DEBUG_TOOLS
// Dev builds: RELIBERTY_RENDERDOC_FRAME=<n[,n...]> triggers a RenderDoc capture of the frame(s)
// around the given render frame numbers (the layer starts capturing at the next frame boundary,
// so trigger at the end of the frame; see docs/debugging.md). Captures go to
// <debug dir>/renderdoc/.
static void MaybeTriggerRenderDocCapture()
{
    static const char* s_frames = Debug::Get("RENDERDOC_FRAME");
    if (s_frames == nullptr)
        return;
    static RENDERDOC_API_1_6_0* s_api = [] () -> RENDERDOC_API_1_6_0* {
#ifdef _WIN32
        HMODULE lib = LoadLibraryA("renderdoc.dll");
        if (lib == nullptr)
        {
            LOGF_IMPL(Utility, "Video", "RenderDoc API not available ({})", GetLastError());
            return nullptr;
        }
        auto getApi = reinterpret_cast<pRENDERDOC_GetAPI>(GetProcAddress(lib, "RENDERDOC_GetAPI"));
#else
        void* lib = dlopen("librenderdoc.so", RTLD_NOW | RTLD_LOCAL);
        if (lib == nullptr)
        {
            LOGF_IMPL(Utility, "Video", "RenderDoc API not available: {}", dlerror());
            return nullptr;
        }
        auto getApi = reinterpret_cast<pRENDERDOC_GetAPI>(dlsym(lib, "RENDERDOC_GetAPI"));
#endif
        void* api = nullptr;
        if (getApi == nullptr || getApi(eRENDERDOC_API_Version_1_6_0, &api) != 1 || api == nullptr)
        {
            LOGF_IMPL(Utility, "Video", "{}", "RenderDoc GetAPI failed");
            return nullptr;
        }
        RENDERDOC_API_1_6_0* result = static_cast<RENDERDOC_API_1_6_0*>(api);
        std::string dir = Debug::LiveDirectory().string() + "/renderdoc";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::string path = dir + "/cap";
        result->SetCaptureFilePathTemplate(path.c_str());
        LOGF_IMPL(Utility, "Video", "RenderDoc capture template {}", path);
        return result;
    }();
    if (s_api == nullptr)
        return;
    // Trigger when the current index is one of the listed frames (comma separated).
    for (const char* p = s_frames; *p; )
    {
        char* end = nullptr;
        const long frame = strtol(p, &end, 10);
        if (end == p)
            break;
        if (frame == long(g_renderFrameIndex))
        {
            s_api->TriggerCapture();
            LOGF_IMPL(Utility, "Video", "RenderDoc capture triggered at frame {}", g_renderFrameIndex);
            break;
        }
        p = *end == ',' ? end + 1 : end;
    }
}
#endif
// RELIBERTY_GPU_PROFILE_FRAME=<n>: GPU timestamps at every framebuffer change of render frame n,
// logged per pass once the frame finished on the GPU. With RELIBERTY_GPU_PROFILE_DRAWS also after
// every Xenos draw, logged as totals per shader pair (time between the end of the previous draw or
// pass and the end of this one, so state changes and bubbles count towards the next draw).
static constexpr uint32_t kProfileQueries = 8192;
static std::unique_ptr<RenderQueryPool> g_profilePool;
static std::vector<std::string> g_profileLabels; // label of the pass starting at query i
static int32_t g_profileSlot = -1;               // frame slot holding the profile, -1 none
static std::atomic<bool> g_profileRecorded{ false };
// Dev builds: the live file gpu_profile profiles the next frame of a running game the same way
// (contents "draws": with the per-draw timestamps); set by the command processor's live checks.
static std::atomic<uint32_t> g_profileRequest{ 0 }; // 1: passes, 2: passes and draws
static uint32_t g_liveProfileFrame = ~0u;
static bool g_liveProfileDraws = false;
static uint32_t ProfileFrame()
{
    static const uint32_t s_frame = [] { const char* v = Debug::Get("GPU_PROFILE_FRAME"); return v ? uint32_t(strtoul(v, nullptr, 10)) : ~0u; }();
    return s_frame != ~0u ? s_frame : g_liveProfileFrame;
}
struct ProfileDrawInfo
{
    uint32_t query; // the timestamp after the draw
    const char* vs;
    const char* ps;
    uint32_t count; // indices or vertices
};
static std::vector<ProfileDrawInfo> g_profileDraws;
static void ProfileDraw(const char* vs, const char* ps, uint32_t count);

// Per-frame render thread counters, logged with the frame stats.
static struct
{
    uint32_t framebufferChanges, pipelineBinds, vsUploads, psUploads, sharedUploads, vertexBinds, indexBinds, flushes;
    uint64_t vsSwapBytes, psSwapBytes; // guest constants actually byte-swapped (not the whole buffer)
} g_renderCounters;

static RenderViewport g_viewport(0.0f, 0.0f, 1280.0f, 720.0f);
static PipelineState g_pipelineState;
static int32_t g_depthBias;
static float g_slopeScaledDepthBias;
static uint32_t g_vertexShaderConstants[0x400];
static uint32_t g_pixelShaderConstants[0x380];
// Host-endian copy of the guest (big-endian) constant arrays. A draw uploads this whole buffer,
// because the shader can read any register, but only the dwords a command actually changed are
// byte-swapped into it. Foliage and shadow casters are one draw per object: swapping all 4 KB
// of vertex constants for each of them, in a scalar loop, was several milliseconds on the render
// thread while the GPU sat idle.
static uint32_t g_vertexShaderConstantsHost[0x400];
static uint32_t g_pixelShaderConstantsHost[0x380];
static bool g_vertexConstantsHostReady = false;
static bool g_pixelConstantsHostReady = false;

static void ByteSwapConstants(uint32_t* destination, const uint32_t* source, uint32_t bytes)
{
    for (uint32_t i = 0; i < bytes / 4; i++)
        destination[i] = ByteSwap(source[i]);
}
static SharedConstants g_sharedConstants;
// Xenos draws set the D3D9 half-pixel offset themselves (from the viewport, see XenosBridge::ProcDraw).
static bool g_halfPixelOffsetOverride = false;
static float g_halfPixelOffsetOverrideX = 0.0f, g_halfPixelOffsetOverrideY = 0.0f;
// Slots 0-15: pixel/shared samplers; 16-19: Xenos vertex texture fetch constants 16-19.
static GuestTexture* g_textures[20];
static RenderSamplerDesc g_samplerDescs[20];

static uint32_t& SharedTexture2DIndex(uint32_t i) { return i < 16 ? g_sharedConstants.texture2DIndices[i] : g_sharedConstants.vertexTexture2DIndices[i - 16]; }
static uint32_t& SharedTexture2DArrayIndex(uint32_t i) { return i < 16 ? g_sharedConstants.texture2DArrayIndices[i] : g_sharedConstants.vertexTexture2DArrayIndices[i - 16]; }
static uint32_t& SharedTextureCubeIndex(uint32_t i) { return i < 16 ? g_sharedConstants.textureCubeIndices[i] : g_sharedConstants.vertexTextureCubeIndices[i - 16]; }
static uint32_t& SharedSamplerIndex(uint32_t i) { return i < 16 ? g_sharedConstants.samplerIndices[i] : g_sharedConstants.vertexSamplerIndices[i - 16]; }
static bool g_scissorTestEnable = false;
static RenderRect g_scissorRect;
static RenderVertexBufferView g_vertexBufferViews[16];
static RenderInputSlot g_inputSlots[16];
static RenderIndexBufferView g_indexBufferView({}, 0, RenderFormat::R16_UINT);

struct DirtyStates
{
    bool renderTargetAndDepthStencil;
    bool viewport;
    bool pipelineState;
    bool depthBias;
    bool sharedConstants;
    bool scissorRect;
    bool vertexShaderConstants;
    uint8_t vertexStreamFirst;
    uint8_t vertexStreamLast;
    bool indices;
    bool pixelShaderConstants;

    DirtyStates(bool value)
        : renderTargetAndDepthStencil(value)
        , viewport(value)
        , pipelineState(value)
        , depthBias(value)
        , sharedConstants(value)
        , scissorRect(value)
        , vertexShaderConstants(value)
        , vertexStreamFirst(value ? 0 : 255)
        , vertexStreamLast(value ? 15 : 0)
        , indices(value)
        , pixelShaderConstants(value)
    {
    }
};

static DirtyStates g_dirtyStates(true);

template<typename T>
static void SetDirtyValue(bool& dirtyState, T& dest, const T& src)
{
    if (dest != src)
    {
        dest = src;
        dirtyState = true;
    }
}

static constexpr size_t PROFILER_VALUE_COUNT = 256;
static size_t g_profilerValueIndex;

struct Profiler
{
    std::atomic<double> value;
    double values[PROFILER_VALUE_COUNT];
    std::chrono::steady_clock::time_point start;

    void Begin()
    {
        start = std::chrono::steady_clock::now();
    }

    void End()
    {
        value = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }

    void Set(double v)
    {
        value = v;
    }

    void Reset()
    {
        End();
        Begin();
    }

    double UpdateAndReturnAverage()
    {
        values[g_profilerValueIndex] = value;
        return std::accumulate(values, values + PROFILER_VALUE_COUNT, 0.0) / PROFILER_VALUE_COUNT;
    }
};

static double g_applicationValues[PROFILER_VALUE_COUNT];
static Profiler g_gpuFrameProfiler;
static Profiler g_presentProfiler;
static Profiler g_frameFenceProfiler;
static Profiler g_presentWaitProfiler;
static Profiler g_swapChainAcquireProfiler;

static bool g_profilerVisible;
static bool g_profilerWasToggled;

static constexpr Backend g_backend = Backend::VULKAN;

// Swap chain calls (present, wait, acquire, resize) and the display sync's present wait polls
// from its own thread: Vulkan wants the swap chain externally synchronised.
static std::mutex g_swapChainMutex;

static bool g_triangleStripWorkaround = false;

static std::unique_ptr<RenderInterface> g_interface;
static std::unique_ptr<RenderDevice> g_device;

static RenderDeviceCapabilities g_capabilities;

static constexpr size_t NUM_FRAMES = 2;
static constexpr size_t NUM_QUERIES = 2;

static uint32_t g_frame = 0;
static uint32_t g_nextFrame = 1;

static std::unique_ptr<RenderCommandQueue> g_queue;
static std::unique_ptr<RenderCommandList> g_commandLists[NUM_FRAMES];
static std::unique_ptr<RenderCommandList> g_presentCommandLists[NUM_FRAMES]; // the frame's swap chain blit
static uint32_t g_frameSubmits = 0; // parts of the current frame sent early (SplitSubmit)
static std::unique_ptr<RenderCommandFence> g_commandFences[NUM_FRAMES];
static std::unique_ptr<RenderQueryPool> g_queryPools[NUM_FRAMES];
static bool g_commandListStates[NUM_FRAMES];

static Mutex g_copyMutex;
static std::unique_ptr<RenderCommandQueue> g_copyQueue;
static std::unique_ptr<RenderCommandList> g_copyCommandList;
static std::unique_ptr<RenderCommandFence> g_copyCommandFence;

static std::unique_ptr<RenderSwapChain> g_swapChain;
static bool g_swapChainValid;

static constexpr RenderFormat BACKBUFFER_FORMAT = RenderFormat::B8G8R8A8_UNORM;

static std::unique_ptr<RenderCommandSemaphore> g_acquireSemaphores[NUM_FRAMES];

// Per present rather than per frame slot: with the present thread a frame's present can still be
// queued when the command processor reuses the frame's slot.
static constexpr size_t NUM_PRESENT_SLOTS = 3;
static constexpr uint64_t MAX_QUEUED_PRESENTS = NUM_PRESENT_SLOTS - 1;
static uint32_t g_presentSlot = 0;  // of the frame being recorded
static std::unique_ptr<RenderCommandSemaphore> g_renderSemaphores[NUM_PRESENT_SLOTS];
static std::unique_ptr<RenderCommandFence> g_presentFences[NUM_PRESENT_SLOTS];  // GPU done, for the present thread
static uint32_t g_backBufferIndex;
static std::unique_ptr<GuestSurface> g_backBufferHolder;
static GuestSurface* g_backBuffer;

static std::unique_ptr<RenderTexture> g_intermediaryBackBufferTexture;
static uint32_t g_intermediaryBackBufferTextureWidth;
static uint32_t g_intermediaryBackBufferTextureHeight;
static uint32_t g_intermediaryBackBufferTextureDescriptorIndex;

static std::unique_ptr<RenderPipeline> g_gammaCorrectionPipeline;

static std::unique_ptr<RenderDescriptorSet> g_textureDescriptorSet;
static std::unique_ptr<RenderDescriptorSet> g_samplerDescriptorSet;

static constexpr uint32_t CONDITIONAL_SURVEY_MAX = 64;
static std::unique_ptr<RenderBuffer> g_conditionalSurveyBuffer;
static std::unique_ptr<RenderDescriptorSet> g_conditionalSurveyDescriptorSet;

enum
{
    TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D,
    TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D_ARRAY,
    TEXTURE_DESCRIPTOR_NULL_TEXTURE_CUBE,
    TEXTURE_DESCRIPTOR_NULL_COUNT
};

struct TextureDescriptorAllocator
{
    Mutex mutex;
    uint32_t capacity = TEXTURE_DESCRIPTOR_NULL_COUNT;
    std::vector<uint32_t> freed;

    uint32_t allocate()
    {
        std::lock_guard lock(mutex);

        uint32_t value;
        if (!freed.empty())
        {
            value = freed.back();
            freed.pop_back();
        }
        else
        {
            value = capacity;
            ++capacity;
        }

        return value;
    }

    void free(uint32_t value)
    {
        assert(value != NULL);
        std::lock_guard lock(mutex);
        freed.push_back(value);
    }
};

static std::unique_ptr<RenderTexture> g_blankTextures[TEXTURE_DESCRIPTOR_NULL_COUNT];
static std::unique_ptr<RenderTextureView> g_blankTextureViews[TEXTURE_DESCRIPTOR_NULL_COUNT];

static TextureDescriptorAllocator g_textureDescriptorAllocator;

static std::unique_ptr<RenderPipelineLayout> g_pipelineLayout;
static xxHashMap<std::unique_ptr<RenderPipeline>> g_pipelines;
// Pipelines created on the render thread (a draw waits for each): count and time per stats window.
static std::atomic<uint32_t> g_pipelineCreates, g_pipelinesTotal;
static std::atomic<uint64_t> g_pipelineCreateNs, g_pipelineCreateMaxNs;
static std::atomic<uint32_t> g_pipelinesPrecompiledUsed;
// Fast-linked shader libraries (WantShaderLibraries). Depth, stencil and cull are
// dynamic, so they are not part of the pipeline hash.
static bool g_useShaderLibraries = false;

// Pipelines earlier sessions created (pipelines.bin in the user folder), compiled at startup on
// worker threads (issue #88). On a miss in g_pipelines the render thread takes a finished one,
// waits for one a worker is compiling, and compiles a queued one itself.
struct PrecompiledPipeline
{
    enum class Status : uint8_t { Queued, Compiling, Done, Taken };
    PipelineState state;
    XXH64_hash_t hash = 0;
    std::unique_ptr<RenderPipeline> pipeline;
    Status status = Status::Queued;
};
static std::mutex g_precompileMutex;
static std::condition_variable g_precompileDone;
static std::vector<PrecompiledPipeline> g_precompiled; // filled before the workers start, never resized
static xxHashMap<size_t> g_precompiledIndex;           // pipeline hash -> g_precompiled index

#ifdef ASYNC_PSO_DEBUG
static std::atomic<uint32_t> g_pipelinesCreatedInRenderThread;
static std::atomic<uint32_t> g_pipelinesCreatedAsynchronously;
static std::atomic<uint32_t> g_pipelinesDropped;
static std::atomic<uint32_t> g_pipelinesCurrentlyCompiling;
static std::string g_pipelineDebugText;
static Mutex g_debugMutex;
#endif

#ifdef PSO_CACHING
static xxHashMap<PipelineState> g_pipelineStatesToCache;
static Mutex g_pipelineCacheMutex;
#endif

static std::atomic<uint32_t> g_compilingPipelineTaskCount;
static std::atomic<uint32_t> g_pendingPipelineTaskCount;

enum class PipelineTaskType
{
    Null,
    DatabaseData,
    PrecompilePipelines,
    RecompilePipelines
};

struct PipelineTask
{
    PipelineTaskType type{};
//    boost::shared_ptr<Hedgehog::Database::CDatabaseData> databaseData;
};

static Mutex g_pipelineTaskMutex;
static std::vector<PipelineTask> g_pipelineTaskQueue;

//static void EnqueuePipelineTask(PipelineTaskType type, const boost::shared_ptr<Hedgehog::Database::CDatabaseData>& databaseData)
//{
//    // Precompiled pipelines deliberately do not increment
//    // this counter to overlap the compilation with intro logos.
//    if (type != PipelineTaskType::PrecompilePipelines)
//        ++g_compilingPipelineTaskCount;
//
//    {
//        std::lock_guard lock(g_pipelineTaskMutex);
//        g_pipelineTaskQueue.emplace_back(type, databaseData);
//    }
//
//    if ((++g_pendingPipelineTaskCount) == 1)
//        g_pendingPipelineTaskCount.notify_one();
//}

static const PipelineState g_pipelineStateCache[] =
{
#include "cache/pipeline_state_cache.h"
};

#include "cache/vertex_element_cache.h"

static uint8_t* const g_vertexDeclarationCache[] =
{
#include "cache/vertex_declaration_cache.h"
};

static xxHashMap<std::pair<uint32_t, std::unique_ptr<RenderSampler>>> g_samplerStates;

static Mutex g_vertexDeclarationMutex;
static xxHashMap<GuestVertexDeclaration*> g_vertexDeclarations;

struct UploadBuffer
{
    static constexpr size_t SIZE = 16 * 1024 * 1024;

    std::unique_ptr<RenderBuffer> buffer;
    uint8_t* memory = nullptr;
    uint64_t deviceAddress = 0;
};

struct UploadAllocator
{
    std::vector<UploadBuffer> buffers;
    uint32_t index = 0;
    uint32_t offset = 0;

    UploadAllocation allocate(uint32_t size, uint32_t alignment)
    {
        assert(size <= UploadBuffer::SIZE);

        offset = (offset + alignment - 1) & ~(alignment - 1);

        if (offset + size > UploadBuffer::SIZE)
        {
            ++index;
            offset = 0;
        }

        if (buffers.size() <= index)
            buffers.resize(index + 1);

        auto& buffer = buffers[index];
        if (buffer.buffer == nullptr)
        {
            buffer.buffer = g_device->createBuffer(RenderBufferDesc::UploadBuffer(UploadBuffer::SIZE, RenderBufferFlag::CONSTANT | RenderBufferFlag::VERTEX | RenderBufferFlag::INDEX | RenderBufferFlag::DEVICE_ADDRESSABLE));
            buffer.memory = reinterpret_cast<uint8_t*>(buffer.buffer->map());
            buffer.deviceAddress = buffer.buffer->getDeviceAddress();
        }
        
        auto ref = buffer.buffer->at(offset);
        offset += size;

        return { ref.ref, ref.offset, buffer.memory + ref.offset, buffer.deviceAddress + ref.offset };
    }

    template<bool TByteSwap, typename T>
    UploadAllocation allocate(const T* memory, uint32_t size, uint32_t alignment)
    {
        auto result = allocate(size, alignment);

        if constexpr (TByteSwap)
        {
            auto destination = reinterpret_cast<T*>(result.memory);

            for (size_t i = 0; i < size; i += sizeof(T))
            {
                *destination = ByteSwap(*memory);
                ++destination;
                ++memory;
            }
        }
        else
        {
            memcpy(result.memory, memory, size);
        }

        return result;
    }

    void reset()
    {
        index = 0;
        offset = 0;
    }
};

static UploadAllocator g_uploadAllocators[NUM_FRAMES];

struct IntermediaryUploadAllocator
{
    static constexpr size_t SIZE = 16 * 1024 * 1024;

    std::vector<std::unique_ptr<uint8_t[]>> buffers;
    uint32_t index = 0;
    uint32_t offset = 0;

    uint8_t* allocate(uint32_t size)
    {
        assert(size <= SIZE);

        if (offset + size > SIZE)
        {
            ++index;
            offset = 0;
        }

        if (buffers.size() <= index)
            buffers.resize(index + 1);

        auto& buffer = buffers[index];
        if (buffer == nullptr)
            buffer = std::make_unique_for_overwrite<uint8_t[]>(SIZE);

        auto result = buffer.get() + offset;
        offset += ((size + 0xF) & ~0xF);

        return result;
    }

    uint8_t* allocate(const void* memory, uint32_t size)
    {
        auto result = allocate(size);
        memcpy(result, memory, size);
        return result;
    }

    void reset()
    {
        index = 0;
        offset = 0;
    }
};

static IntermediaryUploadAllocator g_intermediaryUploadAllocator;

static std::vector<GuestResource*> g_tempResources[NUM_FRAMES];
static std::vector<std::unique_ptr<RenderBuffer>> g_tempBuffers[NUM_FRAMES];
// Released with the frame's other temporary resources, once the GPU is done with it (render
// targets recreated for a new resolution scale, see XenosBridge::ProcRescale).
static std::vector<std::unique_ptr<RenderFramebuffer>> g_tempFramebuffers[NUM_FRAMES];
// Image views that are not members of the guest texture (TAA and depth-as-color stencil
// views). Destroyed with this frame's temporaries, before the images they reference.
static std::vector<std::unique_ptr<RenderTextureView>> g_tempTextureViews[NUM_FRAMES];
static std::vector<uint32_t> g_tempDescriptors[NUM_FRAMES];

template<GuestPrimitiveType PrimitiveType>
struct PrimitiveIndexData
{
    std::vector<uint16_t> indexData;
    RenderBufferReference indexBuffer;
    uint32_t currentIndexCount = 0;

    uint32_t prepare(uint32_t guestPrimCount)
    {
        uint32_t primCount;
        uint32_t indexCountPerPrimitive;

        switch (PrimitiveType)
        {
        case D3DPT_TRIANGLEFAN:
            primCount = guestPrimCount - 2;
            indexCountPerPrimitive = 3; 
            break;
        case D3DPT_QUADLIST:
            primCount = guestPrimCount / 4;
            indexCountPerPrimitive = 6;
            break;
        default:
            assert(false && "Unknown primitive type.");
            break;
        }

        uint32_t indexCount = primCount * indexCountPerPrimitive;

        if (indexData.size() < indexCount)
        {
            const size_t oldPrimCount = indexData.size() / indexCountPerPrimitive;
            indexData.resize(indexCount);

            for (size_t i = oldPrimCount; i < primCount; i++)
            {
                switch (PrimitiveType)
                {
                case D3DPT_TRIANGLEFAN:
                {
                    indexData[i * 3 + 0] = 0;
                    indexData[i * 3 + 1] = static_cast<uint16_t>(i + 1);
                    indexData[i * 3 + 2] = static_cast<uint16_t>(i + 2);
                    break;
                }
                case D3DPT_QUADLIST:
                {
                    indexData[i * 6 + 0] = static_cast<uint16_t>(i * 4 + 0);
                    indexData[i * 6 + 1] = static_cast<uint16_t>(i * 4 + 1);
                    indexData[i * 6 + 2] = static_cast<uint16_t>(i * 4 + 2);

                    indexData[i * 6 + 3] = static_cast<uint16_t>(i * 4 + 0);
                    indexData[i * 6 + 4] = static_cast<uint16_t>(i * 4 + 2);
                    indexData[i * 6 + 5] = static_cast<uint16_t>(i * 4 + 3);
                    break;
                }
                default:
                    assert(false && "Unknown primitive type.");
                    break;
                }
            }
        }

        if (indexBuffer == NULL || currentIndexCount < indexCount)
        {
            auto allocation = g_uploadAllocators[g_frame].allocate<false>(indexData.data(), indexCount * 2, 2);
            indexBuffer = allocation.buffer->at(allocation.offset);
            currentIndexCount = indexCount;
        }

        SetDirtyValue(g_dirtyStates.indices, g_indexBufferView.buffer, indexBuffer);
        SetDirtyValue(g_dirtyStates.indices, g_indexBufferView.size, indexCount * 2);
        SetDirtyValue(g_dirtyStates.indices, g_indexBufferView.format, RenderFormat::R16_UINT);

        return indexCount;
    }

    void reset()
    {
        indexBuffer = {};
        currentIndexCount = 0;
    }
};

static PrimitiveIndexData<D3DPT_TRIANGLEFAN> g_triangleFanIndexData;
static PrimitiveIndexData<D3DPT_QUADLIST> g_quadIndexData;

static void DestructTempResources()
{
    // The descriptor set, framebuffers and image views before the images. External stencil
    // views are not members of the guest texture; destroying the image first faults
    // vkDestroyImageView (2160 -> 1440 -> 2160).
    for (uint32_t descriptor : g_tempDescriptors[g_frame])
        g_textureDescriptorSet->setTexture(descriptor, nullptr, {});
    g_tempFramebuffers[g_frame].clear();
    g_tempTextureViews[g_frame].clear();

    for (auto resource : g_tempResources[g_frame])
    {
        switch (resource->type)
        {
        case ResourceType::Texture:
        case ResourceType::VolumeTexture:
        case ResourceType::ArrayTexture:
        {
            const auto texture = reinterpret_cast<GuestTexture*>(resource);

            if (texture->mappedMemory != nullptr) {
                g_userHeap.Free(texture->mappedMemory);
            }

            g_textureDescriptorSet->setTexture(texture->descriptorIndex, nullptr, {});
            g_textureDescriptorAllocator.free(texture->descriptorIndex);

            if (texture->patchedTexture != nullptr)
            {
                g_textureDescriptorSet->setTexture(texture->patchedTexture->descriptorIndex, nullptr, {});
                g_textureDescriptorAllocator.free(texture->patchedTexture->descriptorIndex);
            }

            texture->~GuestTexture();
            break;
        }

        case ResourceType::VertexBuffer:
        case ResourceType::IndexBuffer:
        {
            const auto buffer = reinterpret_cast<GuestBuffer*>(resource);


            if (buffer->mappedMemory != nullptr)
                g_userHeap.Free(buffer->mappedMemory);

            buffer->~GuestBuffer();
            break;
        }

        case ResourceType::RenderTarget:
        case ResourceType::DepthStencil:
        {
            const auto surface = reinterpret_cast<GuestSurface*>(resource);

            if (surface->descriptorIndex != NULL)
            {
                g_textureDescriptorSet->setTexture(surface->descriptorIndex, nullptr, {});
                g_textureDescriptorAllocator.free(surface->descriptorIndex);
            }

            surface->~GuestSurface();
            break;
        }

        case ResourceType::VertexDeclaration:
            reinterpret_cast<GuestVertexDeclaration*>(resource)->~GuestVertexDeclaration();
            break;

        case ResourceType::VertexShader:
        case ResourceType::PixelShader:
        {
            reinterpret_cast<GuestShader*>(resource)->~GuestShader();
            break;
        }
        }

        g_userHeap.Free(resource);
    }

    g_tempResources[g_frame].clear();
    // Retired GPU buffers die here, two frames after release. A draw in the new frame rebinds
    // whatever index view the previous frame left behind, so drop a view that points at one of them.
    {
        const RenderBuffer* dyingIndex = g_indexBufferView.buffer.ref;
        bool dropIndex = false;
        for (const auto& held : g_tempBuffers[g_frame])
        {
            const RenderBuffer* raw = held.get();
            if (raw == nullptr)
                continue;
            if (raw == dyingIndex)
                dropIndex = true;
            for (auto& view : g_vertexBufferViews)
            {
                if (view.buffer.ref == raw)
                    view.buffer = {};
            }
        }
        if (dropIndex)
        {
            g_indexBufferView.buffer = {};
            g_dirtyStates.indices = false;
            LOGF_IMPL(Utility, "Video", "dropped destroyed index buffer {}", static_cast<const void*>(dyingIndex));
        }
    }
    g_tempBuffers[g_frame].clear();
    for (uint32_t descriptor : g_tempDescriptors[g_frame])
        g_textureDescriptorAllocator.free(descriptor);
    g_tempDescriptors[g_frame].clear();
}

static std::thread::id g_presentThreadId = std::this_thread::get_id();
static std::atomic<bool> g_readyForCommands;

// PPC_FUNC_IMPL(__imp__sub_824ECA00);
// PPC_FUNC(sub_824ECA00)
// {
//     g_readyForCommands.wait(false);
//     g_presentThreadId = std::this_thread::get_id();
//     __imp__sub_824ECA00(ctx, base);
// }

static ankerl::unordered_dense::map<RenderTexture*, RenderTextureLayout> g_barrierMap;

static void AddBarrier(GuestBaseTexture* texture, RenderTextureLayout layout)
{
    if (texture != nullptr && texture->layout != layout)
    {
        g_barrierMap[texture->texture] = layout;
        texture->layout = layout;
    }
}

static std::vector<RenderTextureBarrier> g_barriers;

static void FlushBarriers()
{
    if (!g_barrierMap.empty())
    {
        for (auto& [texture, layout] : g_barrierMap)
            g_barriers.emplace_back(texture, layout);

        g_commandLists[g_frame]->barriers(RenderBarrierStage::GRAPHICS | RenderBarrierStage::COPY, g_barriers);

        g_barrierMap.clear();
        g_barriers.clear();
    }
}

static std::unique_ptr<uint8_t[]> g_shaderCache;

static void LoadEmbeddedResources()
{
    switch (g_backend)
    {
    case Backend::VULKAN:
        g_shaderCache = std::make_unique<uint8_t[]>(g_spirvCacheDecompressedSize);
        ZSTD_decompress(g_shaderCache.get(), g_spirvCacheDecompressedSize, g_compressedSpirvCache, g_spirvCacheCompressedSize);
        break;
    default:
        assert(false);
    }
}

enum class CsdFilterState
{
    Unknown,
    On,
    Off
};

static CsdFilterState g_csdFilterState;

static ankerl::unordered_dense::set<GuestSurface*> g_pendingSurfaceCopies;
static ankerl::unordered_dense::set<GuestSurface*> g_pendingResolves;

enum class RenderCommandType
{
    SetRenderState,
    DestructResource,
    UnlockTextureRect,
    UnlockBuffer16,
    UnlockBuffer32,
    DrawImGui,
    ExecuteCommandList,
    BeginCommandList,
    StretchRect,
    SetRenderTarget,
    SetDepthStencilSurface,
    ExecutePendingStretchRectCommands,
    Clear,
    SetViewport,
    SetTexture,
    SetScissorRect,
    SetSamplerState,
    SetBooleans,
    SetVertexShaderConstants,
    SetPixelShaderConstants,
    AddPipeline,
    DrawPrimitive,
    DrawIndexedPrimitive,
    DrawPrimitiveUP,
    SetVertexDeclaration,
    SetVertexShader,
    SetStreamSource,
    SetIndices,
    SetPixelShader,
    SetConditionalSurvey,
    SetConditionalRendering,
    XenosDraw,
    XenosPresentSurface,
    XenosUploadTexture,
    XenosResolve,
    XenosClear,
    XenosColorToDepth,
    XenosDepthToColor,
    XenosEdgeCodes,
    XenosTaa,
    XenosRestoreDepth,
    XenosCopyRegion,
    XenosUploadBuffer,
    XenosReleaseBuffer,
    XenosRescale,
};

struct RenderCommand
{
    RenderCommandType type;
    union
    {
        struct
        {
            const void* args;
        } xenos;

        struct
        {
            GuestRenderState type;
            uint32_t value;
        } setRenderState;

        struct 
        {
            GuestResource* resource;
        } destructResource;

        struct
        {
            GuestTexture* texture;
        } unlockTextureRect;

        struct
        {
            GuestBuffer* buffer;
        } unlockBuffer;

        struct 
        {
            GuestDevice* device;
            uint32_t flags;
            GuestTexture* texture;
            uint32_t destSliceOrFace;
        } stretchRect;

        struct 
        {
            GuestSurface* renderTarget;
        } setRenderTarget;

        struct 
        {
            GuestSurface* depthStencil;
        } setDepthStencilSurface;

        struct 
        {
            uint32_t flags;
            float color[4];
            float z;
            uint32_t stencil;
        } clear;

        struct 
        {
            float x;
            float y;
            float width;
            float height;
            float minDepth;
            float maxDepth;
        } setViewport;

        struct 
        {
            uint32_t index;
            GuestTexture* texture;
        } setTexture;

        struct 
        {
            int32_t left;
            int32_t top;
            int32_t right;
            int32_t bottom;
        } setScissorRect;

        struct
        {
            uint32_t index;
            uint32_t data0;
            uint32_t data3;
            uint32_t data5;
        } setSamplerState;

        struct
        {
            uint32_t booleans;
        } setBooleans;

        struct
        {
            uint8_t* memory;
            uint32_t index;
            uint32_t size;
        } setVertexShaderConstants;  
        
        struct
        {
            uint8_t* memory;
            uint32_t index;
            uint32_t size;
        } setPixelShaderConstants;

        struct
        {
            XXH64_hash_t hash;
            RenderPipeline* pipeline;
        } addPipeline;

        struct 
        {
            uint32_t primitiveType; 
            uint32_t startVertex; 
            uint32_t primitiveCount;
        } drawPrimitive;

        struct 
        {
            uint32_t primitiveType;
            int32_t baseVertexIndex; 
            uint32_t startIndex;
            uint32_t primCount;
        } drawIndexedPrimitive;

        struct 
        {
            uint32_t primitiveType;
            uint32_t primitiveCount; 
            uint8_t* vertexStreamZeroData;
            uint32_t vertexStreamZeroSize;
            uint32_t vertexStreamZeroStride;
            CsdFilterState csdFilterState;
        } drawPrimitiveUP;

        struct 
        {
            GuestVertexDeclaration* vertexDeclaration;
        } setVertexDeclaration;

        struct 
        {
            GuestShader* shader;
        } setVertexShader;

        struct 
        {
            uint32_t index;
            GuestBuffer* buffer;
            uint32_t offset;
            uint32_t stride;
        } setStreamSource;

        struct 
        {
            GuestBuffer* buffer;
        } setIndices;

        struct 
        {
            GuestShader* shader;
        } setPixelShader;

        struct
        {
            bool enabled;
            uint32_t index;
        } setConditionalSurvey;

        struct
        {
            bool enabled;
            uint32_t index;
        } setConditionalRendering;
    };
};

static moodycamel::BlockingConcurrentQueue<RenderCommand> g_renderQueue;

namespace XenosBridge
{
    static void ProcDraw(const RenderCommand& cmd);
    static void ProcPresentSurface(const RenderCommand& cmd);
    static void ProcUploadTexture(const RenderCommand& cmd);
    static void ProcResolve(const RenderCommand& cmd);
    static void ProcClear(const RenderCommand& cmd);
    static void ProcColorToDepth(const RenderCommand& cmd);
    static void ProcDepthToColor(const RenderCommand& cmd);
    static void ProcEdgeCodes(const RenderCommand& cmd);
    static void ProcTaa(const RenderCommand& cmd);
    static void ProcRestoreDepth(const RenderCommand& cmd);
    static void ProcCopyRegion(const RenderCommand& cmd);
    static void ProcUploadBuffer(const RenderCommand& cmd);
    static void ProcReleaseBuffer(const RenderCommand& cmd);
    static void ProcRescale(const RenderCommand& cmd);
    static void PassBarrier(uint32_t bit);
    static GuestSurface* g_presentSurface;
    static uint32_t g_presentWidth, g_presentHeight;
    static std::atomic<bool> g_presenting{ false };
}

template<GuestRenderState TType>
static void SetRenderState(GuestDevice* device, uint32_t value)
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::SetRenderState;
    cmd.setRenderState.type = TType;
    cmd.setRenderState.value = value;
    g_renderQueue.enqueue(cmd);
}

static void SetRenderStateUnimplemented(GuestDevice* device, uint32_t value)
{
    LOGF_WARNING("{:x}\n", value);
}

static void SetAlphaTestMode(bool enable)
{
    uint32_t specConstants = 0;
    bool enableAlphaToCoverage = false;

    if (enable)
    {
        enableAlphaToCoverage = g_renderTarget != nullptr && g_renderTarget->sampleCount != RenderSampleCount::COUNT_1;

        if (enableAlphaToCoverage)
            specConstants = SPEC_CONSTANT_ALPHA_TO_COVERAGE;
        else
            specConstants = SPEC_CONSTANT_ALPHA_TEST;
    }

    specConstants |= (g_pipelineState.specConstants & ~(SPEC_CONSTANT_ALPHA_TEST | SPEC_CONSTANT_ALPHA_TO_COVERAGE));

    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.enableAlphaToCoverage, enableAlphaToCoverage);
    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.specConstants, specConstants);
}

static RenderBlend ConvertBlendMode(uint32_t blendMode)
{
    switch (blendMode)
    {
    case D3DBLEND_ZERO:
        return RenderBlend::ZERO;
    case D3DBLEND_ONE:
        return RenderBlend::ONE;
    case D3DBLEND_SRCCOLOR:
        return RenderBlend::SRC_COLOR;
    case D3DBLEND_INVSRCCOLOR:
        return RenderBlend::INV_SRC_COLOR;
    case D3DBLEND_SRCALPHA:
        return RenderBlend::SRC_ALPHA;
    case D3DBLEND_INVSRCALPHA:
        return RenderBlend::INV_SRC_ALPHA;
    case D3DBLEND_DESTCOLOR:
        return RenderBlend::DEST_COLOR;
    case D3DBLEND_INVDESTCOLOR:
        return RenderBlend::INV_DEST_COLOR;
    case D3DBLEND_DESTALPHA:
        return RenderBlend::DEST_ALPHA;
    case D3DBLEND_INVDESTALPHA:
        return RenderBlend::INV_DEST_ALPHA;
    default:
        assert(false && "Invalid blend mode");
        return RenderBlend::ZERO;
    }
}

static RenderBlendOperation ConvertBlendOp(uint32_t blendOp)
{
    switch (blendOp)
    {
    case D3DBLENDOP_ADD:
        return RenderBlendOperation::ADD;
    case D3DBLENDOP_SUBTRACT:
        return RenderBlendOperation::SUBTRACT;
    case D3DBLENDOP_REVSUBTRACT:
        return RenderBlendOperation::REV_SUBTRACT;
    case D3DBLENDOP_MIN:
        return RenderBlendOperation::MIN;
    case D3DBLENDOP_MAX:
        return RenderBlendOperation::MAX;
    default:
        assert(false && "Unknown blend operation");
        return RenderBlendOperation::ADD;
    }
}

static RenderComparisonFunction ConvertCompareFunc(uint32_t compareFunc)
{
    switch (compareFunc)
    {
    case D3DCMP_NEVER:
        return RenderComparisonFunction::NEVER;
    case D3DCMP_LESS:
        return RenderComparisonFunction::LESS;
    case D3DCMP_EQUAL:
        return RenderComparisonFunction::EQUAL;
    case D3DCMP_LESSEQUAL:
        return RenderComparisonFunction::LESS_EQUAL;
    case D3DCMP_GREATER:
        return RenderComparisonFunction::GREATER;
    case D3DCMP_NOTEQUAL:
        return RenderComparisonFunction::NOT_EQUAL;
    case D3DCMP_GREATEREQUAL:
        return RenderComparisonFunction::GREATER_EQUAL;
    case D3DCMP_ALWAYS:
        return RenderComparisonFunction::ALWAYS;
    default:
        assert(false && "Unknown comparison function");
        return RenderComparisonFunction::NEVER;
    }
}

static RenderStencilOp ConvertStencilOp(uint32_t stencilOp)
{
    switch (stencilOp)
    {
    case D3DSTENCILOP_KEEP:
        return RenderStencilOp::KEEP;
    case D3DSTENCILOP_ZERO:
        return RenderStencilOp::ZERO;
    case D3DSTENCILOP_REPLACE:
        return RenderStencilOp::REPLACE;
    case D3DSTENCILOP_INCRSAT:
        return RenderStencilOp::INCREMENT_AND_CLAMP;
    case D3DSTENCILOP_DECRSAT:
        return RenderStencilOp::DECREMENT_AND_CLAMP;
    case D3DSTENCILOP_INVERT:
        return RenderStencilOp::INVERT;
    case D3DSTENCILOP_INCR:
        return RenderStencilOp::INCREMENT_AND_WRAP;
    case D3DSTENCILOP_DECR:
        return RenderStencilOp::DECREMENT_AND_WRAP;
    default:
        assert(false && "Unknown stencil op");
        return RenderStencilOp::KEEP;
    }
}

static void ProcSetRenderState(const RenderCommand& cmd)
{
    uint32_t value = cmd.setRenderState.value;

    switch (cmd.setRenderState.type)
    {
    case D3DRS_ZENABLE:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.zEnable, value != 0);
        g_dirtyStates.renderTargetAndDepthStencil |= g_dirtyStates.pipelineState;
        break;
    }
    case D3DRS_ZWRITEENABLE:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.zWriteEnable, value != 0);
        break;
    }
    case D3DRS_STENCILENABLE:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilEnable, value != 0);
        g_dirtyStates.renderTargetAndDepthStencil |= g_dirtyStates.pipelineState;
        break;
    }
    case D3DRS_TWOSIDEDSTENCILMODE:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilTwoSided, value != 0);
        break;
    }
    case D3DRS_ALPHATESTENABLE:
    {
        SetAlphaTestMode(value != 0);
        break;
    }
    case D3DRS_SRCBLEND:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.srcBlend, ConvertBlendMode(value));
        break;
    }
    case D3DRS_DESTBLEND:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.destBlend, ConvertBlendMode(value));
        break;
    }
    case D3DRS_CULLMODE:
    {
        RenderCullMode cullMode;

        switch (value) {
        case D3DCULL_NONE_CCW:
        case D3DCULL_NONE_CW:
            cullMode = RenderCullMode::NONE;
            break;
        case D3DCULL_FRONT_CCW:
        case D3DCULL_FRONT_CW:
            cullMode = RenderCullMode::FRONT;
            break;
        case D3DCULL_BACK_CCW:
        case D3DCULL_BACK_CW:
            cullMode = RenderCullMode::BACK;
            break;
        default:
            assert(false && "Invalid cull mode");
            cullMode = RenderCullMode::NONE;
            break;
        }

        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.cullMode, cullMode);
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.frontFace, value < D3DCULL_NONE_CW ? RenderFrontFace::COUNTER_CLOCKWISE : RenderFrontFace::CLOCKWISE);
        break;
    }
    case D3DRS_ZFUNC:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.zFunc, ConvertCompareFunc(value));
        break;
    }
    case D3DRS_STENCILFUNC:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilFunc, ConvertCompareFunc(value));
        break;
    }
    case D3DRS_STENCILFAIL:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilFail, ConvertStencilOp(value));
        break;
    }
    case D3DRS_STENCILZFAIL:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilZFail, ConvertStencilOp(value));
        break;
    }
    case D3DRS_STENCILPASS:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilPass, ConvertStencilOp(value));
        break;
    }
    case D3DRS_CCW_STENCILFUNC:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilFuncCCW, ConvertCompareFunc(value));
        break;
    }
    case D3DRS_CCW_STENCILFAIL:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilFailCCW, ConvertStencilOp(value));
        break;
    }
    case D3DRS_CCW_STENCILZFAIL:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilZFailCCW, ConvertStencilOp(value));
        break;
    }
    case D3DRS_CCW_STENCILPASS:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilPassCCW, ConvertStencilOp(value));
        break;
    }
    case D3DRS_STENCILREF:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilRef, value);
        break;
    }
    case D3DRS_STENCILMASK:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilMask, value);
        break;
    }
    case D3DRS_STENCILWRITEMASK:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.stencilWriteMask, value);
        break;
    }
    case D3DRS_ALPHAREF:
    {
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.alphaThreshold, float(value) / 256.0f);
        break;
    }
    case D3DRS_ALPHABLENDENABLE:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.alphaBlendEnable, value != 0);
        break;
    }
    case D3DRS_BLENDOP:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.blendOp, ConvertBlendOp(value));
        break;
    }
    case D3DRS_SCISSORTESTENABLE:
    {
        // HACK: Ignore scissor test on depth-only draws to allow CSM:3 to properly scale
        if (g_pipelineState.depthStencilFormat == RenderFormat::UNKNOWN || g_pipelineState.renderTargetFormat != RenderFormat::UNKNOWN)
            SetDirtyValue(g_dirtyStates.scissorRect, g_scissorTestEnable, value != 0);
        break;
    }
    case D3DRS_SLOPESCALEDEPTHBIAS:
    {
        if (g_capabilities.dynamicDepthBias)
            SetDirtyValue(g_dirtyStates.depthBias, g_slopeScaledDepthBias, *reinterpret_cast<float*>(&value));
        else 
            SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.slopeScaledDepthBias, *reinterpret_cast<float*>(&value));

        break;
    }
    case D3DRS_DEPTHBIAS:
    {
        if (g_capabilities.dynamicDepthBias)
            SetDirtyValue(g_dirtyStates.depthBias, g_depthBias, int32_t(*reinterpret_cast<float*>(&value) * (1 << 24)));
        else
            SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.depthBias, int32_t(*reinterpret_cast<float*>(&value)* (1 << 24)));

        break;
    }
    case D3DRS_SRCBLENDALPHA:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.srcBlendAlpha, ConvertBlendMode(value));
        break;
    }
    case D3DRS_DESTBLENDALPHA:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.destBlendAlpha, ConvertBlendMode(value));
        break;
    }
    case D3DRS_BLENDOPALPHA:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.blendOpAlpha, ConvertBlendOp(value));
        break;
    }
    case D3DRS_COLORWRITEENABLE:
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.colorWriteEnable, value);
        g_dirtyStates.renderTargetAndDepthStencil |= g_dirtyStates.pipelineState;
        break;
    }
    case D3DRS_CLIPPLANEENABLE:
    {
        // HACK: Only check for clip pane 0
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.clipPlaneEnabled, (value & 1) == 1);
    }
    }
}

static const std::pair<GuestRenderState, PPCFunc*> g_setRenderStateFunctions[] =
{
    { D3DRS_ZENABLE, HostToGuestFunction<SetRenderState<D3DRS_ZENABLE>> },
    { D3DRS_ZWRITEENABLE, HostToGuestFunction<SetRenderState<D3DRS_ZWRITEENABLE>> },
    { D3DRS_ALPHATESTENABLE, HostToGuestFunction<SetRenderState<D3DRS_ALPHATESTENABLE>> },
    { D3DRS_SRCBLEND, HostToGuestFunction<SetRenderState<D3DRS_SRCBLEND>> },
    { D3DRS_DESTBLEND, HostToGuestFunction<SetRenderState<D3DRS_DESTBLEND>> },
    { D3DRS_CULLMODE, HostToGuestFunction<SetRenderState<D3DRS_CULLMODE>> },
    { D3DRS_ZFUNC, HostToGuestFunction<SetRenderState<D3DRS_ZFUNC>> },
    { D3DRS_ALPHAREF, HostToGuestFunction<SetRenderState<D3DRS_ALPHAREF>> },
    { D3DRS_ALPHABLENDENABLE, HostToGuestFunction<SetRenderState<D3DRS_ALPHABLENDENABLE>> },
    { D3DRS_BLENDOP, HostToGuestFunction<SetRenderState<D3DRS_BLENDOP>> },
    { D3DRS_SCISSORTESTENABLE, HostToGuestFunction<SetRenderState<D3DRS_SCISSORTESTENABLE>> },
    { D3DRS_SLOPESCALEDEPTHBIAS, HostToGuestFunction<SetRenderState<D3DRS_SLOPESCALEDEPTHBIAS>> },
    { D3DRS_DEPTHBIAS, HostToGuestFunction<SetRenderState<D3DRS_DEPTHBIAS>> },
    { D3DRS_SRCBLENDALPHA, HostToGuestFunction<SetRenderState<D3DRS_SRCBLENDALPHA>> },
    { D3DRS_DESTBLENDALPHA, HostToGuestFunction<SetRenderState<D3DRS_DESTBLENDALPHA>> },
    { D3DRS_BLENDOPALPHA, HostToGuestFunction<SetRenderState<D3DRS_BLENDOPALPHA>> },
    { D3DRS_COLORWRITEENABLE, HostToGuestFunction<SetRenderState<D3DRS_COLORWRITEENABLE>> },
    { D3DRS_STENCILENABLE, HostToGuestFunction<SetRenderState<D3DRS_STENCILENABLE>> },
    { D3DRS_TWOSIDEDSTENCILMODE, HostToGuestFunction<SetRenderState<D3DRS_TWOSIDEDSTENCILMODE>> },
    { D3DRS_STENCILFAIL, HostToGuestFunction<SetRenderState<D3DRS_STENCILFAIL>> },
    { D3DRS_STENCILZFAIL, HostToGuestFunction<SetRenderState<D3DRS_STENCILZFAIL>> },
    { D3DRS_STENCILPASS, HostToGuestFunction<SetRenderState<D3DRS_STENCILPASS>> },
    { D3DRS_STENCILFUNC, HostToGuestFunction<SetRenderState<D3DRS_STENCILFUNC>> },
    { D3DRS_STENCILREF, HostToGuestFunction<SetRenderState<D3DRS_STENCILREF>> },
    { D3DRS_STENCILMASK, HostToGuestFunction<SetRenderState<D3DRS_STENCILMASK>> },
    { D3DRS_STENCILWRITEMASK, HostToGuestFunction<SetRenderState<D3DRS_STENCILWRITEMASK>> },
    { D3DRS_CCW_STENCILFAIL, HostToGuestFunction<SetRenderState<D3DRS_CCW_STENCILFAIL>> },
    { D3DRS_CCW_STENCILZFAIL, HostToGuestFunction<SetRenderState<D3DRS_CCW_STENCILZFAIL>> },
    { D3DRS_CCW_STENCILPASS, HostToGuestFunction<SetRenderState<D3DRS_CCW_STENCILPASS>> },
    { D3DRS_CCW_STENCILFUNC, HostToGuestFunction<SetRenderState<D3DRS_CCW_STENCILFUNC>> },
    { D3DRS_CLIPPLANEENABLE, HostToGuestFunction<SetRenderState<D3DRS_CLIPPLANEENABLE>> }
};

static std::unique_ptr<RenderShader> g_copyShader;

static std::unique_ptr<RenderShader> g_copyColorShader;
static ankerl::unordered_dense::map<RenderFormat, std::unique_ptr<RenderPipeline>> g_copyColorPipelines;
static std::unique_ptr<RenderPipeline> g_copyDepthPipeline;

static std::unique_ptr<RenderShader> g_resolveMsaaColorShaders[3];
static ankerl::unordered_dense::map<RenderFormat, std::array<std::unique_ptr<RenderPipeline>, 3>> g_resolveMsaaColorPipelines;
static std::unique_ptr<RenderPipeline> g_resolveMsaaDepthPipelines[3];

enum
{
    GAUSSIAN_BLUR_3X3,
    GAUSSIAN_BLUR_5X5,
    GAUSSIAN_BLUR_7X7,
    GAUSSIAN_BLUR_9X9,
    GAUSSIAN_BLUR_COUNT
};

static std::unique_ptr<GuestShader> g_gaussianBlurShaders[GAUSSIAN_BLUR_COUNT];

static std::unique_ptr<GuestShader> g_csdFilterShader;
static GuestShader* g_csdShader;



#define CREATE_SHADER(NAME) \
    g_device->createShader(g_##NAME##_spirv, sizeof(g_##NAME##_spirv), "shaderMain", RenderShaderFormat::SPIRV)

static constexpr size_t TEXTURE_DESCRIPTOR_SIZE = 32768;
static constexpr size_t SAMPLER_DESCRIPTOR_SIZE = 1024;

static std::unique_ptr<GuestTexture> g_imFontTexture;
static std::unique_ptr<RenderPipelineLayout> g_imPipelineLayout;
static std::unique_ptr<RenderPipeline> g_imPipeline;
static std::unique_ptr<RenderPipeline> g_imAdditivePipeline;

template<typename T>
static void ExecuteCopyCommandList(const T& function)
{
    std::lock_guard lock(g_copyMutex);

    g_copyCommandList->begin();
    function();
    g_copyCommandList->end();
    g_copyQueue->executeCommandLists(g_copyCommandList.get(), g_copyCommandFence.get());
    g_copyQueue->waitForCommandFence(g_copyCommandFence.get());
}

static constexpr uint32_t PITCH_ALIGNMENT = 0x100;
static constexpr uint32_t PLACEMENT_ALIGNMENT = 0x200;

struct ImGuiPushConstants
{
    ImVec2 boundsMin{};
    ImVec2 boundsMax{};
    ImU32 gradientTopLeft{};
    ImU32 gradientTopRight{};
    ImU32 gradientBottomRight{};
    ImU32 gradientBottomLeft{};
    uint32_t shaderModifier{};
    uint32_t texture2DDescriptorIndex{};
    ImVec2 displaySize{};
    ImVec2 inverseDisplaySize{};
    ImVec2 origin{ 0.0f, 0.0f };
    ImVec2 scale{ 1.0f, 1.0f };
    ImVec2 proceduralOrigin{ 0.0f, 0.0f };
    float outline{};
};

static void CreateImGuiBackend()
{
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

    // Debug overlays (FPS counter, F1 profiler) only: imgui's built-in font.
    io.Fonts->AddFontDefault();
    ImGuiMenu::AddFonts(io.Fonts);
    MenuKit::AddFonts(io.Fonts);

    ImGui_ImplSDL3_InitForOther(GameWindow::s_pWindow);

    io.Fonts->Build();

    g_imFontTexture = std::make_unique<GuestTexture>(ResourceType::Texture);

    uint8_t* pixels;
    int width, height;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

    RenderTextureDesc textureDesc;
    textureDesc.dimension = RenderTextureDimension::TEXTURE_2D;
    textureDesc.width = width;
    textureDesc.height = height;
    textureDesc.depth = 1;
    textureDesc.mipLevels = 1;
    textureDesc.arraySize = 1;
    textureDesc.format = RenderFormat::R8G8B8A8_UNORM;

    g_imFontTexture->textureHolder = g_device->createTexture(textureDesc);
    g_imFontTexture->texture = g_imFontTexture->textureHolder.get();

    uint32_t rowPitch = (width * 4 + PITCH_ALIGNMENT - 1) & ~(PITCH_ALIGNMENT - 1);
    uint32_t slicePitch = (rowPitch * height + PLACEMENT_ALIGNMENT - 1) & ~(PLACEMENT_ALIGNMENT - 1);
    auto uploadBuffer = g_device->createBuffer(RenderBufferDesc::UploadBuffer(slicePitch));
    uint8_t* mappedMemory = reinterpret_cast<uint8_t*>(uploadBuffer->map());

    if (rowPitch == (width * 4))
    {
        memcpy(mappedMemory, pixels, slicePitch);
    }
    else
    {
        for (size_t i = 0; i < height; i++)
        {
            memcpy(mappedMemory, pixels, width * 4);
            pixels += width * 4;
            mappedMemory += rowPitch;
        }
    }

    uploadBuffer->unmap();

    ExecuteCopyCommandList([&]
        {
            g_copyCommandList->barriers(RenderBarrierStage::COPY, RenderTextureBarrier(g_imFontTexture->texture, RenderTextureLayout::COPY_DEST));

            g_copyCommandList->copyTextureRegion(
                RenderTextureCopyLocation::Subresource(g_imFontTexture->texture, 0),
                RenderTextureCopyLocation::PlacedFootprint(uploadBuffer.get(), RenderFormat::R8G8B8A8_UNORM, width, height, 1, rowPitch / 4, 0));
        });

    g_imFontTexture->layout = RenderTextureLayout::COPY_DEST;

    RenderTextureViewDesc textureViewDesc;
    textureViewDesc.format = textureDesc.format;
    textureViewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
    textureViewDesc.mipLevels = 1;
    g_imFontTexture->textureView = g_imFontTexture->texture->createTextureView(textureViewDesc);

    g_imFontTexture->descriptorIndex = g_textureDescriptorAllocator.allocate();
    g_textureDescriptorSet->setTexture(g_imFontTexture->descriptorIndex, g_imFontTexture->texture, RenderTextureLayout::SHADER_READ, g_imFontTexture->textureView.get());

    io.Fonts->SetTexID(g_imFontTexture.get());

    RenderPipelineLayoutBuilder pipelineLayoutBuilder;
    pipelineLayoutBuilder.begin(false, true);

    RenderDescriptorSetBuilder descriptorSetBuilder;
    descriptorSetBuilder.begin();
    descriptorSetBuilder.addTexture(0, TEXTURE_DESCRIPTOR_SIZE);
    descriptorSetBuilder.end(true, TEXTURE_DESCRIPTOR_SIZE);
    pipelineLayoutBuilder.addDescriptorSet(descriptorSetBuilder);

    descriptorSetBuilder.begin();
    descriptorSetBuilder.addSampler(0, SAMPLER_DESCRIPTOR_SIZE);
    descriptorSetBuilder.end(true, SAMPLER_DESCRIPTOR_SIZE);
    pipelineLayoutBuilder.addDescriptorSet(descriptorSetBuilder);

    pipelineLayoutBuilder.addPushConstant(0, 2, sizeof(ImGuiPushConstants), RenderShaderStageFlag::VERTEX | RenderShaderStageFlag::PIXEL);

    pipelineLayoutBuilder.end();
    g_imPipelineLayout = pipelineLayoutBuilder.create(g_device.get());

    auto vertexShader = CREATE_SHADER(imgui_vs);
    auto pixelShader = CREATE_SHADER(imgui_ps);

    RenderInputElement inputElements[3];
    inputElements[0] = RenderInputElement("POSITION", 0, 0, RenderFormat::R32G32_FLOAT, 0, offsetof(ImDrawVert, pos));
    inputElements[1] = RenderInputElement("TEXCOORD", 0, 1, RenderFormat::R32G32_FLOAT, 0, offsetof(ImDrawVert, uv));
    inputElements[2] = RenderInputElement("COLOR", 0, 2, RenderFormat::R8G8B8A8_UNORM, 0, offsetof(ImDrawVert, col));

    RenderInputSlot inputSlot(0, sizeof(ImDrawVert));

    RenderGraphicsPipelineDesc pipelineDesc;
    pipelineDesc.pipelineLayout = g_imPipelineLayout.get();
    pipelineDesc.vertexShader = vertexShader.get();
    pipelineDesc.pixelShader = pixelShader.get();
    pipelineDesc.renderTargetFormat[0] = BACKBUFFER_FORMAT;
    pipelineDesc.renderTargetBlend[0] = RenderBlendDesc::AlphaBlend();
    pipelineDesc.renderTargetCount = 1;
    pipelineDesc.inputElements = inputElements;
    pipelineDesc.inputElementsCount = std::size(inputElements);
    pipelineDesc.inputSlots = &inputSlot;
    pipelineDesc.inputSlotsCount = 1;
    g_imPipeline = g_device->createGraphicsPipeline(pipelineDesc);

    pipelineDesc.renderTargetBlend[0].dstBlend = RenderBlend::ONE;
    g_imAdditivePipeline = g_device->createGraphicsPipeline(pipelineDesc);

}

// Vulkan with present wait: presents go out from their own thread once the GPU has finished the
// frame, at the point of the refresh cycle the display sync picks (gpu/display_sync.h), while the
// command processor goes on with the next frames. A present released before the GPU was done
// showed a refresh late whenever the GPU took longer than the time left (4K, driving). The
// command processor waits only for the GPU, as without the thread: waiting for the previous
// frame's release cost up to a refresh per frame in heavy scenes.
struct PresentJob
{
    uint32_t backBuffer;
    uint32_t slot;
    bool submitted;  // the frame's submission signals g_presentFences[slot]
    uint64_t serial;
    int64_t ready;  // when the present thread saw the GPU done (steady_clock ns), 0 = not yet
};

static std::mutex g_presentMutex;
static std::condition_variable g_presentCondition;
static std::deque<PresentJob> g_presentJobs;
static uint64_t g_presentSerial = 0;    // jobs queued (command processor)
static uint64_t g_presentedSerial = 0;  // jobs done (g_presentMutex)
static std::atomic<bool> g_presentFailed{ false };
// Without present wait, the display sync's refreshes come from the OS's vblank events (Windows).
static bool g_vblankEvents = false;

static bool UsePresentThread()
{
    return g_capabilities.presentWait || g_vblankEvents;
}

static bool PresentFrame(uint32_t backBuffer, uint32_t slot)
{
    RenderCommandSemaphore* signalSemaphores[] = { g_renderSemaphores[slot].get() };
    bool valid;
    {
        std::lock_guard lock(g_swapChainMutex);
        valid = g_swapChain->present(backBuffer, signalSemaphores, std::size(signalSemaphores));
    }

    // When each frame reaches the screen, for the display sync.
    if (valid && g_capabilities.presentWait)
    {
        auto* swapChain = static_cast<plume::VulkanSwapChain*>(g_swapChain.get());
        DisplaySync::AfterPresent(swapChain->currentPresentId, [swapChain](uint64_t id)
        {
            std::lock_guard lock(g_swapChainMutex);
            if (static_cast<plume::VulkanSwapChain*>(g_swapChain.get()) != swapChain)
                return -1;
            const VkResult result = vkWaitForPresentKHR(swapChain->commandQueue->device->vk, swapChain->vk, id, 0);
            return result == VK_SUCCESS ? 1 : result == VK_TIMEOUT ? 0 : -1;
        });
    }
    return valid;
}

// While a frame is held: when the GPU finishes the next one, for the display sync's slack.
static void StampNextReady()
{
    std::lock_guard lock(g_presentMutex);
    if (g_presentJobs.empty())
        return;

    PresentJob& next = g_presentJobs.front();
    if (!next.submitted || next.ready != 0)
        return;

    auto* fence = static_cast<plume::VulkanCommandFence*>(g_presentFences[next.slot].get());
    if (vkGetFenceStatus(fence->device->vk, fence->vk) == VK_SUCCESS)
        next.ready = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void PresentThread()
{
    while (true)
    {
        PresentJob job;
        {
            std::unique_lock lock(g_presentMutex);
            g_presentCondition.wait(lock, [] { return !g_presentJobs.empty(); });
            job = g_presentJobs.front();
            g_presentJobs.pop_front();
        }

        // Stats (logged every 300 presents): queue depth, GPU wait, release hold, present call.
        static double s_queued = 0, s_fenceMs = 0, s_holdMs = 0, s_presentMs = 0, s_presentMaxMs = 0;
        static uint32_t s_count = 0;
        auto msSince = [](std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); };
        {
            std::lock_guard lock(g_presentMutex);
            s_queued += double(g_presentSerial - job.serial);
        }

        auto start = std::chrono::steady_clock::now();
        if (job.submitted)
            g_queue->waitForCommandFence(g_presentFences[job.slot].get());
        s_fenceMs += msSince(start);
        DisplaySync::Timeline("gpudone", job.serial);
        if (job.ready == 0)
            job.ready = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();

        start = std::chrono::steady_clock::now();
        DisplaySync::BeforePresent(Config::VSync, job.ready, StampNextReady);
        s_holdMs += msSince(start);
        DisplaySync::Timeline("release", job.serial);

        start = std::chrono::steady_clock::now();
        if (!PresentFrame(job.backBuffer, job.slot))
            g_presentFailed = true;
        const double presentMs = msSince(start);
        s_presentMs += presentMs;
        s_presentMaxMs = std::max(s_presentMaxMs, presentMs);

        {
            std::lock_guard lock(g_presentMutex);
            g_presentedSerial = job.serial;
        }
        g_presentCondition.notify_all();

        if (++s_count == 300)
        {
            LOGF_IMPL(Utility, "Video", "present thread (avg over 300): {:.2f} more queued, gpu wait {:.2f} ms, hold {:.2f} ms, present call {:.2f} ms (max {:.2f})",
                s_queued / 300, s_fenceMs / 300, s_holdMs / 300, s_presentMs / 300, s_presentMaxMs);
            s_queued = s_fenceMs = s_holdMs = s_presentMs = s_presentMaxMs = 0;
            s_count = 0;
        }
    }
}

static void QueuePresent(uint32_t backBuffer, uint32_t slot, bool submitted)
{
    static std::once_flag s_started;
    std::call_once(s_started, [] { std::thread(PresentThread).detach(); });

    {
        std::lock_guard lock(g_presentMutex);
        g_presentJobs.push_back(PresentJob{ backBuffer, slot, submitted, ++g_presentSerial, 0 });
    }
    g_presentCondition.notify_all();
}

// Signals `fence` once everything submitted to the queue so far has finished: the present
// thread's own GPU-done fence, as the command processor resets the frame's fence when it reuses
// the slot, which can be before the present thread has got to it.
static void SignalPresentFence(RenderCommandFence* fence)
{
    auto* queue = static_cast<plume::VulkanCommandQueue*>(g_queue.get())->queue;
    std::lock_guard lock(*queue->mutex);
    vkQueueSubmit(queue->vk, 0, nullptr, static_cast<plume::VulkanCommandFence*>(fence)->vk);
}

// Until the present thread has presented job `serial` (and with it its slot's semaphore and fence).
static void WaitForPresents(uint64_t serial)
{
    std::unique_lock lock(g_presentMutex);
    g_presentCondition.wait(lock, [serial] { return g_presentedSerial >= serial; });
}

static bool AcquireBackBuffer()
{
    // Polled, so waiting for a free image never holds the swap chain lock the present thread needs
    // for the present that frees one.
    if (UsePresentThread())
    {
        auto* swapChain = static_cast<plume::VulkanSwapChain*>(g_swapChain.get());
        auto* semaphore = static_cast<plume::VulkanCommandSemaphore*>(g_acquireSemaphores[g_frame].get());
        while (!g_presentFailed)
        {
            VkResult result;
            {
                std::lock_guard lock(g_swapChainMutex);
                result = vkAcquireNextImageKHR(swapChain->commandQueue->device->vk, swapChain->vk, 0, semaphore->vk, VK_NULL_HANDLE, &g_backBufferIndex);
            }
            if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
                return true;
            if (result != VK_NOT_READY && result != VK_TIMEOUT)
                return false;
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        return false;
    }
    std::lock_guard lock(g_swapChainMutex);
    return g_swapChain->acquireTexture(g_acquireSemaphores[g_frame].get(), &g_backBufferIndex);
}

// Present mode override (live file present_mode: fifo, mailbox or immediate; missing = the VSync
// setting). FIFO lets the Wayland WSI hold the acquire until the compositor has shown the previous
// frame, on top of DisplaySync's own pacing.
static std::atomic<int> g_presentModeRequest{ -1 };

static void ApplyPresentMode()
{
    const int request = g_presentModeRequest.load(std::memory_order_relaxed);
    if (request < 0 || g_backend == Backend::D3D12)
        return;
    auto* swapChain = static_cast<plume::VulkanSwapChain*>(g_swapChain.get());
    uint32_t count = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(swapChain->commandQueue->device->physicalDevice, swapChain->surface, &count, nullptr);
    std::vector<VkPresentModeKHR> modes(count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(swapChain->commandQueue->device->physicalDevice, swapChain->surface, &count, modes.data());
    const VkPresentModeKHR mode = VkPresentModeKHR(request);
    if (std::find(modes.begin(), modes.end(), mode) == modes.end())
    {
        static int s_logged = -1;
        if (std::exchange(s_logged, request) != request)
            LOGF_IMPL(Utility, "Video", "present mode {} not supported by the surface", request);
        return;
    }
    if (swapChain->requiredPresentMode != mode && swapChain->createdPresentMode != mode)
        LOGF_IMPL(Utility, "Video", "present mode {} (0 immediate, 1 mailbox, 2 fifo)", request);
    swapChain->requiredPresentMode = mode;
}

// acquire = false: the frame's image is acquired later, when the frame is submitted
// (ProcExecuteCommandList).
static void CheckSwapChain(bool acquire = true)
{
    g_swapChain->setVsyncEnabled(Config::VSync);
    ApplyPresentMode();
    g_swapChainValid &= !g_swapChain->needsResize();
    g_swapChainValid &= !g_presentFailed.exchange(false);

    if (!g_swapChainValid)
    {
        Video::WaitForGPU();
        g_backBuffer->framebuffers.clear();
        std::lock_guard lock(g_swapChainMutex);
        g_swapChainValid = g_swapChain->resize();
        DisplaySync::Reset();
        g_needsResize = g_swapChainValid;
    }

    if (g_swapChainValid && acquire)
    {
        g_swapChainAcquireProfiler.Begin();
        g_swapChainValid = AcquireBackBuffer();
        g_swapChainAcquireProfiler.End();
    }

    if (g_needsResize)
    {
        Video::ComputeViewportDimensions();
        g_needsResize = false; // was never cleared: the viewport was recomputed every frame
    }

    g_backBuffer->width = Video::s_viewportWidth;
    g_backBuffer->height = Video::s_viewportHeight;
}

static void ApplyAnisotropyChange();

static void BeginCommandList()
{
    g_renderTarget = g_backBuffer;
    g_depthStencil = nullptr;
    g_framebuffer = nullptr;

    g_pipelineState.renderTargetFormat = BACKBUFFER_FORMAT;
    g_pipelineState.depthStencilFormat = RenderFormat::UNKNOWN;

    if (g_swapChainValid)
    {
        uint32_t width = Video::s_viewportWidth;
        uint32_t height = Video::s_viewportHeight;

        if (g_intermediaryBackBufferTextureWidth != width ||
            g_intermediaryBackBufferTextureHeight != height)
        {
            if (g_intermediaryBackBufferTextureDescriptorIndex == NULL)
                g_intermediaryBackBufferTextureDescriptorIndex = g_textureDescriptorAllocator.allocate();

            Video::WaitForGPU(); // Fine to wait for GPU, this'll only happen during resize.

            g_intermediaryBackBufferTexture = g_device->createTexture(RenderTextureDesc::Texture2D(width, height, 1, BACKBUFFER_FORMAT, RenderTextureFlag::RENDER_TARGET));
            g_textureDescriptorSet->setTexture(g_intermediaryBackBufferTextureDescriptorIndex, g_intermediaryBackBufferTexture.get(), RenderTextureLayout::SHADER_READ);

            g_intermediaryBackBufferTextureWidth = width;
            g_intermediaryBackBufferTextureHeight = height;

            g_backBuffer->framebuffers.clear();
        }

        g_backBuffer->texture = g_intermediaryBackBufferTexture.get();
    }
    else
    {
        g_backBuffer->texture = g_backBuffer->textureHolder.get();
    }

    g_backBuffer->layout = RenderTextureLayout::UNKNOWN;

    for (size_t i = 0; i < 16; i++)
    {
        g_sharedConstants.texture2DIndices[i] = TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D;
        g_sharedConstants.texture2DArrayIndices[i] = TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D_ARRAY;
        g_sharedConstants.textureCubeIndices[i] = TEXTURE_DESCRIPTOR_NULL_TEXTURE_CUBE;
    }
    for (size_t i = 0; i < 4; i++)
    {
        g_sharedConstants.vertexTexture2DIndices[i] = TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D;
        g_sharedConstants.vertexTexture2DArrayIndices[i] = TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D_ARRAY;
        g_sharedConstants.vertexTextureCubeIndices[i] = TEXTURE_DESCRIPTOR_NULL_TEXTURE_CUBE;
    }

    memset(g_textures, 0, sizeof(g_textures));

    auto& commandList = g_commandLists[g_frame];

    commandList->begin();
    commandList->resetQueryPool(g_queryPools[g_frame].get(), 0, NUM_QUERIES);
    commandList->writeTimestamp(g_queryPools[g_frame].get(), 0);
    if (g_profileRequest.load(std::memory_order_relaxed) != 0 && !g_profileRecorded)
    {
        g_liveProfileDraws = g_profileRequest.exchange(0) == 2;
        if (g_profilePool == nullptr)
            g_profilePool = g_device->createQueryPool(kProfileQueries);
        g_liveProfileFrame = g_renderFrameIndex;
        LOGF_IMPL(Utility, "Video", "gpu profile of frame {} requested{}", g_renderFrameIndex, g_liveProfileDraws ? " (draws)" : "");
    }
    if (g_profilePool != nullptr && g_renderFrameIndex == ProfileFrame())
    {
        commandList->resetQueryPool(g_profilePool.get(), 0, kProfileQueries);
        commandList->writeTimestamp(g_profilePool.get(), 0);
        g_profileLabels.assign(1, "frame start");
        g_profileDraws.clear();
    }
    commandList->setGraphicsPipelineLayout(g_pipelineLayout.get());
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 1);
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 2);
    commandList->setGraphicsDescriptorSet(g_samplerDescriptorSet.get(), 3);
    commandList->setGraphicsDescriptorSet(g_conditionalSurveyDescriptorSet.get(), 4);
    ApplyAnisotropyChange();

    g_readyForCommands = true;
    g_readyForCommands.notify_one();
}

static const char *DeviceTypeName(RenderDeviceType type);

// For bug reports: most of them depend on the GPU and its driver.
static void LogDevice()
{
    const RenderDeviceDescription& device = g_device->getDescription();
    const uint64_t version = device.driverVersion;
    // Vulkan leaves the number's layout to the driver.
    std::string driver = fmt::format("{}.{}.{}", version >> 22, (version >> 12) & 0x3FF, version & 0xFFF);
    if (device.vendor == RenderDeviceVendor::NVIDIA)
        driver = fmt::format("{}.{:02}", version >> 22, (version >> 14) & 0xFF);
#ifdef _WIN32
    else if (device.vendor == RenderDeviceVendor::INTEL)
        driver = fmt::format("{}.{}", version >> 14, version & 0x3FFF);
#endif
    LOGF_IMPL(Utility, "Video", "GPU: {} ({}), driver {} (0x{:X}), {} MB", device.name, DeviceTypeName(device.type), driver, version,
        device.dedicatedVideoMemory >> 20);
}

bool Video::CreateHostDevice(const char *sdlVideoDriver, bool graphicsApiRetry)
{
    (void)graphicsApiRetry;

    for (uint32_t i = 0; i < 16; i++)
        g_inputSlots[i].index = i;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();

    GameWindow::Init(sdlVideoDriver);


    // Attempt to create the possible backends using a vector of function pointers. Whichever succeeds first will be the chosen API.
    using RenderInterfaceFunction = std::unique_ptr<RenderInterface>(void);
    std::vector<RenderInterfaceFunction *> interfaceFunctions;

    interfaceFunctions.push_back(CreateVulkanInterfaceWrapper);

    for (size_t i = 0; i < interfaceFunctions.size(); i++)
    {
        RenderInterfaceFunction* interfaceFunction = interfaceFunctions[i];

        {
            g_interface = interfaceFunction();
            if (g_interface == nullptr)
            {
                continue;
            }

            g_device = g_interface->createDevice(Config::GraphicsDevice);
            if (g_device != nullptr)
            {
                const RenderDeviceDescription &deviceDescription = g_device->getDescription();
                
                // Enable triangle strip workaround if we are on AMD, as there is a bug where
                // restart indices cause triangles to be culled incorrectly. Converting them to degenerate triangles fixes it.
                g_triangleStripWorkaround = (deviceDescription.vendor == RenderDeviceVendor::AMD);

                break;
            }
        }
    }

    if (g_device == nullptr)
    {
        return false;
    }


    g_capabilities = g_device->getCapabilities();
    LogDevice();

    LoadEmbeddedResources();

    g_queue = g_device->createCommandQueue(RenderCommandListType::DIRECT);

    for (auto& commandList : g_commandLists)
        commandList = g_queue->createCommandList();

    for (auto& commandList : g_presentCommandLists)
        commandList = g_queue->createCommandList();

    for (auto& commandFence : g_commandFences)
        commandFence = g_device->createCommandFence();

    for (auto& queryPool : g_queryPools)
        queryPool = g_device->createQueryPool(NUM_QUERIES);
    if (ProfileFrame() != ~0u)
        g_profilePool = g_device->createQueryPool(kProfileQueries);

    g_copyQueue = g_device->createCommandQueue(RenderCommandListType::COPY);
    g_copyCommandList = g_copyQueue->createCommandList();
    g_copyCommandFence = g_device->createCommandFence();

    uint32_t bufferCount = 2;

    switch (Config::TripleBuffering)
    {
    case ETripleBuffering::Auto:
        switch (g_backend) {
        case Backend::VULKAN:
            // 3 with or without present wait. Without it (AMD's Windows driver) there is no present
            // thread, and with 2 images a frame that misses two refreshes at 120 Hz waits for the
            // other image to leave the screen: the game locked at exactly 40 fps (issue #84).
            bufferCount = 3;
            break;
        case Backend::D3D12:
            // Defaulting to 3 is fine on D3D12 thanks to flip discard model.
            bufferCount = 3;
            break;
        case Backend::METAL:
            bufferCount = 2;
            break;
        }

        break;
    case ETripleBuffering::On:
        bufferCount = 3;
        break;
    case ETripleBuffering::Off:
        bufferCount = 2;
        break;
    }

    g_swapChain = g_queue->createSwapChain(GameWindow::s_renderWindow, bufferCount, BACKBUFFER_FORMAT, Config::MaxFrameLatency);
#ifdef _WIN32
    if (!g_capabilities.presentWait)
        g_vblankEvents = DisplaySync::StartVblankEvents(GameWindow::s_renderWindow);
#endif
    if (UsePresentThread())
    {
        // Up to MAX_QUEUED_PRESENTS frames wait on the present thread when the next image is
        // acquired; with fewer spare images the acquire waits for the next release. The images
        // are made on the first resize.
        auto* swapChain = static_cast<plume::VulkanSwapChain*>(g_swapChain.get());
        VkSurfaceCapabilitiesKHR caps = {};
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR(swapChain->commandQueue->device->physicalDevice, swapChain->surface, &caps);
        uint32_t count = caps.minImageCount + uint32_t(MAX_QUEUED_PRESENTS);
        if (caps.maxImageCount != 0)
            count = std::min(count, caps.maxImageCount);
        swapChain->textureCount = std::max(swapChain->textureCount, count);
        LOGF_IMPL(Utility, "Video", "swap chain: {} images requested (surface minimum {}, maximum {})", swapChain->textureCount, caps.minImageCount, caps.maxImageCount);
    }
    g_swapChain->setVsyncEnabled(Config::VSync);
    g_swapChainValid = !g_swapChain->needsResize();

    for (auto& acquireSemaphore : g_acquireSemaphores)
        acquireSemaphore = g_device->createCommandSemaphore();
    
    for (auto& renderSemaphore : g_renderSemaphores)
        renderSemaphore = g_device->createCommandSemaphore();

    for (auto& presentFence : g_presentFences)
        presentFence = g_device->createCommandFence();

    RenderPipelineLayoutBuilder pipelineLayoutBuilder;
    pipelineLayoutBuilder.begin(false, true);
    
    RenderDescriptorSetBuilder descriptorSetBuilder;
    descriptorSetBuilder.begin();
    descriptorSetBuilder.addTexture(0, TEXTURE_DESCRIPTOR_SIZE);
    descriptorSetBuilder.end(true, TEXTURE_DESCRIPTOR_SIZE);
    
    g_textureDescriptorSet = descriptorSetBuilder.create(g_device.get());
    
    for (size_t i = 0; i < TEXTURE_DESCRIPTOR_NULL_COUNT; i++)
    {
        auto& texture = g_blankTextures[i];
        auto& textureView = g_blankTextureViews[i];

        RenderTextureDesc desc;
        desc.width = 1;
        desc.height = 1;
        desc.depth = 1;
        desc.mipLevels = 1;
        desc.format = RenderFormat::R8_UNORM;

        RenderTextureViewDesc viewDesc;
        viewDesc.format = desc.format;
        viewDesc.componentMapping = RenderComponentMapping(RenderSwizzle::ZERO, RenderSwizzle::ZERO, RenderSwizzle::ZERO, RenderSwizzle::ZERO);
        viewDesc.mipLevels = 1;

        switch (i)
        {
        case TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D:
            desc.dimension = RenderTextureDimension::TEXTURE_2D;
            desc.arraySize = 1;
            viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
            break;

        case TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D_ARRAY:
            desc.dimension = RenderTextureDimension::TEXTURE_2D;
            desc.arraySize = 1;
            viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
            break;

        case TEXTURE_DESCRIPTOR_NULL_TEXTURE_CUBE:
            desc.dimension = RenderTextureDimension::TEXTURE_2D;
            desc.arraySize = 6;
            desc.flags = RenderTextureFlag::CUBE;
            viewDesc.dimension = RenderTextureViewDimension::TEXTURE_CUBE;
            break;

        default:
            assert(false && "Unknown null descriptor dimension");
            break;
        }

        texture = g_device->createTexture(desc);
        textureView = texture->createTextureView(viewDesc);

        g_textureDescriptorSet->setTexture(i, texture.get(), RenderTextureLayout::SHADER_READ, textureView.get());
    }

    pipelineLayoutBuilder.addDescriptorSet(descriptorSetBuilder);
    pipelineLayoutBuilder.addDescriptorSet(descriptorSetBuilder);
    pipelineLayoutBuilder.addDescriptorSet(descriptorSetBuilder);
    
    descriptorSetBuilder.begin();
    descriptorSetBuilder.addSampler(0, SAMPLER_DESCRIPTOR_SIZE);
    descriptorSetBuilder.end(true, SAMPLER_DESCRIPTOR_SIZE);
    
    g_samplerDescriptorSet = descriptorSetBuilder.create(g_device.get());
    auto& [descriptorIndex, sampler] = g_samplerStates[XXH3_64bits(&g_samplerDescs[0], sizeof(RenderSamplerDesc))];
    descriptorIndex = 1;
    sampler = g_device->createSampler(g_samplerDescs[0]);
    g_samplerDescriptorSet->setSampler(0, sampler.get());

    pipelineLayoutBuilder.addDescriptorSet(descriptorSetBuilder);

    RenderBufferDesc conditionalSurveyBufferDesc;
    conditionalSurveyBufferDesc.size = CONDITIONAL_SURVEY_MAX * sizeof(uint32_t);
    conditionalSurveyBufferDesc.heapType = RenderHeapType::DEFAULT;
    conditionalSurveyBufferDesc.flags = RenderBufferFlag::STORAGE | RenderBufferFlag::UNORDERED_ACCESS;
    g_conditionalSurveyBuffer = g_device->createBuffer(conditionalSurveyBufferDesc);

    RenderDescriptorSetBuilder conditionalSurveyDescriptorSetBuilder;
    conditionalSurveyDescriptorSetBuilder.begin();
    conditionalSurveyDescriptorSetBuilder.addReadWriteStructuredBuffer(0);
    conditionalSurveyDescriptorSetBuilder.end();
    g_conditionalSurveyDescriptorSet = conditionalSurveyDescriptorSetBuilder.create(g_device.get());

    RenderBufferStructuredView conditionalSurveyStructuredView(sizeof(uint32_t));
    g_conditionalSurveyDescriptorSet->setBuffer(0, g_conditionalSurveyBuffer.get(), 0, &conditionalSurveyStructuredView);

    pipelineLayoutBuilder.addDescriptorSet(conditionalSurveyDescriptorSetBuilder);

    if (g_backend != Backend::D3D12)
    {
        pipelineLayoutBuilder.addPushConstant(0, 4, 24, RenderShaderStageFlag::VERTEX | RenderShaderStageFlag::PIXEL);
    }
    else
    {
        pipelineLayoutBuilder.addRootDescriptor(0, 4, RenderRootDescriptorType::CONSTANT_BUFFER);
        pipelineLayoutBuilder.addRootDescriptor(1, 4, RenderRootDescriptorType::CONSTANT_BUFFER);
        pipelineLayoutBuilder.addRootDescriptor(2, 4, RenderRootDescriptorType::CONSTANT_BUFFER);
        pipelineLayoutBuilder.addPushConstant(3, 4, 4, RenderShaderStageFlag::PIXEL); // For copy/resolve shaders.
    }
    pipelineLayoutBuilder.end();
    
    g_pipelineLayout = pipelineLayoutBuilder.create(g_device.get());

    g_copyShader = CREATE_SHADER(copy_vs);
    g_copyColorShader = CREATE_SHADER(copy_color_ps);
    auto copyDepthShader = CREATE_SHADER(copy_depth_ps);

    RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = g_pipelineLayout.get();
    desc.vertexShader = g_copyShader.get();
    desc.pixelShader = copyDepthShader.get();
    desc.depthFunction = RenderComparisonFunction::ALWAYS;
    desc.depthEnabled = true;
    desc.depthWriteEnabled = true;
    desc.depthTargetFormat = RenderFormat::D32_FLOAT_S8_UINT;
    g_copyDepthPipeline = g_device->createGraphicsPipeline(desc);

    g_resolveMsaaColorShaders[0] = CREATE_SHADER(resolve_msaa_color_2x);
    g_resolveMsaaColorShaders[1] = CREATE_SHADER(resolve_msaa_color_4x);
    g_resolveMsaaColorShaders[2] = CREATE_SHADER(resolve_msaa_color_8x);

    for (size_t i = 0; i < std::size(g_resolveMsaaDepthPipelines); i++)
    {
        std::unique_ptr<RenderShader> pixelShader;
        switch (i)
        {
        case 0:
            pixelShader = CREATE_SHADER(resolve_msaa_depth_2x);
            break;
        case 1:
            pixelShader = CREATE_SHADER(resolve_msaa_depth_4x);
            break;
        case 2:
            pixelShader = CREATE_SHADER(resolve_msaa_depth_8x);
            break;
        }

        desc = {};
        desc.pipelineLayout = g_pipelineLayout.get();
        desc.vertexShader = g_copyShader.get();
        desc.pixelShader = pixelShader.get();
        desc.depthFunction = RenderComparisonFunction::ALWAYS;
        desc.depthEnabled = true;
        desc.depthWriteEnabled = true;
        desc.depthTargetFormat = RenderFormat::D32_FLOAT_S8_UINT;
        g_resolveMsaaDepthPipelines[i] = g_device->createGraphicsPipeline(desc);
    }

    for (auto& shader : g_gaussianBlurShaders)
        shader = std::make_unique<GuestShader>(ResourceType::PixelShader);

    g_gaussianBlurShaders[GAUSSIAN_BLUR_3X3]->shader = CREATE_SHADER(gaussian_blur_3x3);
    g_gaussianBlurShaders[GAUSSIAN_BLUR_5X5]->shader = CREATE_SHADER(gaussian_blur_5x5);
    g_gaussianBlurShaders[GAUSSIAN_BLUR_7X7]->shader = CREATE_SHADER(gaussian_blur_7x7);
    g_gaussianBlurShaders[GAUSSIAN_BLUR_9X9]->shader = CREATE_SHADER(gaussian_blur_9x9);

    g_csdFilterShader = std::make_unique<GuestShader>(ResourceType::PixelShader);
    g_csdFilterShader->shader = CREATE_SHADER(csd_filter_ps);



    CreateImGuiBackend();

    auto gammaCorrectionShader = CREATE_SHADER(gamma_correction_ps);

    desc = {};
    desc.pipelineLayout = g_pipelineLayout.get();
    desc.vertexShader = g_copyShader.get();
    desc.pixelShader = gammaCorrectionShader.get();
    desc.renderTargetFormat[0] = BACKBUFFER_FORMAT;
    desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
    desc.renderTargetCount = 1;
    g_gammaCorrectionPipeline = g_device->createGraphicsPipeline(desc);

    // NOTE: We initially allocate this on host memory to make the installer work, even if the 4 GB memory allocation fails.
    g_backBufferHolder = std::make_unique<GuestSurface>(ResourceType::RenderTarget);

    g_backBuffer = g_backBufferHolder.get();
    g_backBuffer->width = 1280;
    g_backBuffer->height = 720;
    g_backBuffer->format = BACKBUFFER_FORMAT;
    g_backBuffer->textureHolder = g_device->createTexture(RenderTextureDesc::Texture2D(1, 1, 1, BACKBUFFER_FORMAT, RenderTextureFlag::RENDER_TARGET));

    Video::ComputeViewportDimensions();
    CheckSwapChain(false);
    BeginCommandList();

    RenderTextureBarrier blankTextureBarriers[TEXTURE_DESCRIPTOR_NULL_COUNT];
    for (size_t i = 0; i < TEXTURE_DESCRIPTOR_NULL_COUNT; i++)
        blankTextureBarriers[i] = RenderTextureBarrier(g_blankTextures[i].get(), RenderTextureLayout::SHADER_READ);

    g_commandLists[g_frame]->barriers(RenderBarrierStage::NONE, blankTextureBarriers, std::size(blankTextureBarriers));

    return true;
}

static uint32_t g_waitForGPUCount = 0;

void Video::WaitForGPU()
{
    g_waitForGPUCount++;
    WaitForPresents(g_presentSerial);

    // Wait for all queued frames to finish.
    for (size_t i = 0; i < NUM_FRAMES; i++)
    {
        if (g_commandListStates[i])
        {
            g_queue->waitForCommandFence(g_commandFences[i].get());
            g_commandListStates[i] = false;
        }
    }

    // Execute an empty command list and wait for it to end to guarantee that any remaining presentation has finished.
    g_commandLists[0]->begin();
    g_commandLists[0]->end();
    g_queue->executeCommandLists(g_commandLists[0].get(), g_commandFences[0].get());
    g_queue->waitForCommandFence(g_commandFences[0].get());
}

static uint32_t getSetAddress(uint32_t base, int index) {
    uint32_t entryOffset = index * 0xC;
    uint32_t entryAddress = base + entryOffset;
    uint32_t setAddress = entryAddress + sizeof(uint32_t);
    return setAddress;
}

static uint32_t CreateDevice(uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, be<uint32_t>* a6)
{
    LOGF_WARNING("{:p} {:p} {:p} {:p} {:p} {:p}\n", reinterpret_cast<void*>(a1), reinterpret_cast<void*>(a2), reinterpret_cast<void*>(a3), reinterpret_cast<void*>(a4), reinterpret_cast<void*>(a5), reinterpret_cast<void*>(a6));
    g_xdbfTextureCache = std::unordered_map<uint16_t, GuestTexture *>();

    // for (auto &achievement : g_xdbfWrapper.GetAchievements(XDBF_LANGUAGE_ENGLISH))
    // {
    //     // huh?
    //     if (!achievement.pImageBuffer || !achievement.ImageBufferSize)
    //         continue;

    //     g_xdbfTextureCache[achievement.ID] =
    //         LoadTexture((uint8_t *)achievement.pImageBuffer, achievement.ImageBufferSize).release();
    // }

    // Move backbuffer to guest memory.
    assert(!g_memory.IsInMemoryRange(g_backBuffer) && g_backBufferHolder != nullptr);
    g_backBuffer = g_userHeap.AllocPhysical<GuestSurface>(std::move(*g_backBufferHolder));

    // Check for stale reference. BeginCommandList() gets called before CreateDevice() which is where the assignment happens.
    if (g_renderTarget == g_backBufferHolder.get()) g_renderTarget = g_backBuffer;
    if (g_depthStencil == g_backBufferHolder.get()) g_depthStencil = g_backBuffer;

    // Free the host backbuffer.
    g_backBufferHolder = nullptr;

    auto device = g_userHeap.AllocPhysical<GuestDevice>();
    memset(device, 0, sizeof(*device));

    // Append render state functions to the end of guest function table.
    uint32_t functionOffsetUnimplemented = g_game.codeBase + g_game.codeSize;
    g_memory.InsertFunction(functionOffsetUnimplemented, HostToGuestFunction<SetRenderStateUnimplemented>);
    
    uint32_t functionOffset = 0x82B79868;
    for (size_t i = 0; i < std::size(device->setRenderStateFunctions); i++) {
        device->setRenderStateFunctions[i] = functionOffsetUnimplemented;
    }

    // InsertFucntion doesn't work, so we have to do this manually in the end
    for (auto& [state, function] : g_setRenderStateFunctions)
    {
        auto funcOffset = getSetAddress(functionOffset, state/4);
        uint32_t addr = __builtin_bswap32(*(uint32_t*)g_memory.Translate(funcOffset));
        printf("state %d of %x is %x\n", state, funcOffset, addr);
        g_memory.InsertFunction(addr, function);
        device->setRenderStateFunctions[state / 4] = addr;
    }

    for (size_t i = 0; i < std::size(device->setSamplerStateFunctions); i++)
        device->setSamplerStateFunctions[i] = *reinterpret_cast<uint32_t*>(g_memory.Translate(0x82B79CFC + i * 0xC));

    device->viewport.width = 1280.0f;
    device->viewport.height = 720.0f;
    device->viewport.maxZ = 1.0f;

    *a6 = g_memory.MapVirtual(device);

    return 0;
}

static void DestructResource(GuestResource* resource) 
{
    // Needed for hack in CreateSurface (remove if fix it)
    if (resource->type == ResourceType::RenderTarget || resource->type == ResourceType::DepthStencil)
    {
        const auto surface = reinterpret_cast<GuestSurface*>(resource);
        if (surface->wasCached) {
            return;
        }
    }
    RenderCommand cmd;
    cmd.type = RenderCommandType::DestructResource;
    cmd.destructResource.resource = resource;
    g_renderQueue.enqueue(cmd);
}

static void ProcDestructResource(const RenderCommand& cmd)
{
    const auto& args = cmd.destructResource;
    g_tempResources[g_frame].push_back(args.resource);
}

static uint32_t ComputeTexturePitch(GuestTexture* texture)
{
    return (texture->width * RenderFormatSize(texture->format) + PITCH_ALIGNMENT - 1) & ~(PITCH_ALIGNMENT - 1);
}

static void LockTextureRect(GuestTexture* texture, uint32_t, GuestLockedRect* lockedRect) 
{
    uint32_t pitch = ComputeTexturePitch(texture);
    uint32_t slicePitch = pitch * texture->height;

    if (texture->mappedMemory == nullptr)
        texture->mappedMemory = g_userHeap.AllocPhysical(slicePitch, 0x10);

    lockedRect->pitch = pitch;
    lockedRect->bits = g_memory.MapVirtual(texture->mappedMemory);
}

static void UnlockTextureRect(GuestTexture* texture) 
{
    assert(std::this_thread::get_id() == g_presentThreadId);

    RenderCommand cmd;
    cmd.type = RenderCommandType::UnlockTextureRect;
    cmd.unlockTextureRect.texture = texture;
    g_renderQueue.enqueue(cmd);
}

static void ProcUnlockTextureRect(const RenderCommand& cmd)
{
    const auto& args = cmd.unlockTextureRect;

    AddBarrier(args.texture, RenderTextureLayout::COPY_DEST);
    FlushBarriers();

    uint32_t pitch = ComputeTexturePitch(args.texture);
    uint32_t slicePitch = pitch * args.texture->height;

    auto allocation = g_uploadAllocators[g_frame].allocate(slicePitch, PLACEMENT_ALIGNMENT);
    memcpy(allocation.memory, args.texture->mappedMemory, slicePitch);

    g_commandLists[g_frame]->copyTextureRegion(
        RenderTextureCopyLocation::Subresource(args.texture->texture, 0),
        RenderTextureCopyLocation::PlacedFootprint(allocation.buffer, args.texture->format, args.texture->width, args.texture->height, 1, pitch / RenderFormatSize(args.texture->format), allocation.offset));
}

static void* LockBuffer(GuestBuffer* buffer, uint32_t flags)
{
    buffer->lockedReadOnly = (flags & 0x10) != 0;

    if (buffer->mappedMemory == nullptr)
        buffer->mappedMemory = g_userHeap.AllocPhysical(buffer->dataSize, 0x10);

    return buffer->mappedMemory;
}

static void* LockVertexBuffer(GuestBuffer* buffer, uint32_t, uint32_t, uint32_t flags)
{
    return LockBuffer(buffer, flags);
}

static std::atomic<uint32_t> g_bufferUploadCount = 0;

template<typename T>
static void UnlockBuffer(GuestBuffer* buffer, bool useCopyQueue)
{
    auto copyBuffer = [&](T* dest)
        {
            auto src = reinterpret_cast<const T*>(buffer->mappedMemory);

            for (size_t i = 0; i < buffer->dataSize; i += sizeof(T))
            {
                *dest = ByteSwap(*src);
                ++dest;
                ++src;
            }
        };

    if (useCopyQueue && g_capabilities.gpuUploadHeap)
    {
        copyBuffer(reinterpret_cast<T*>(buffer->buffer->map()));
        buffer->buffer->unmap();
    }
    else
    {
        auto uploadBuffer = g_device->createBuffer(RenderBufferDesc::UploadBuffer(buffer->dataSize));
        copyBuffer(reinterpret_cast<T*>(uploadBuffer->map()));
        uploadBuffer->unmap();

        if (useCopyQueue)
        {
            ExecuteCopyCommandList([&]
                {
                    g_copyCommandList->copyBufferRegion(buffer->buffer->at(0), uploadBuffer->at(0), buffer->dataSize);
                });
        }
        else
        {
            auto& commandList = g_commandLists[g_frame];

            commandList->barriers(RenderBarrierStage::COPY, RenderBufferBarrier(buffer->buffer.get(), RenderBufferAccess::WRITE));
            commandList->copyBufferRegion(buffer->buffer->at(0), uploadBuffer->at(0), buffer->dataSize);
            commandList->barriers(RenderBarrierStage::GRAPHICS, RenderBufferBarrier(buffer->buffer.get(), RenderBufferAccess::READ));

            g_tempBuffers[g_frame].emplace_back(std::move(uploadBuffer));
        }
    }

    g_bufferUploadCount++;
}

template<typename T>
static void UnlockBuffer(GuestBuffer* buffer)
{
    if (!buffer->lockedReadOnly)
    {
        UnlockBuffer<T>(buffer, true);
    }
}

static void ProcUnlockBuffer16(const RenderCommand& cmd)
{
    UnlockBuffer<uint16_t>(cmd.unlockBuffer.buffer, false);
}

static void ProcUnlockBuffer32(const RenderCommand& cmd)
{
    UnlockBuffer<uint32_t>(cmd.unlockBuffer.buffer, false);
}

static void UnlockVertexBuffer(GuestBuffer* buffer)
{
    UnlockBuffer<uint32_t>(buffer);
}

static void GetVertexBufferDesc(GuestBuffer* buffer, GuestBufferDesc* desc) 
{
    desc->size = buffer->dataSize;
}

static void* LockIndexBuffer(GuestBuffer* buffer, uint32_t, uint32_t, uint32_t flags) 
{
    return LockBuffer(buffer, flags);
}

static void UnlockIndexBuffer(GuestBuffer* buffer) 
{
    if (buffer->guestFormat == D3DFMT_INDEX32)
        UnlockBuffer<uint32_t>(buffer);
    else
        UnlockBuffer<uint16_t>(buffer);
}

static void GetIndexBufferDesc(GuestBuffer* buffer, GuestBufferDesc* desc)
{
    desc->format = buffer->guestFormat;
    desc->size = buffer->dataSize;
}

static void GetSurfaceDesc(GuestSurface* surface, GuestSurfaceDesc* desc) 
{
    if (surface->width == 0 && surface->height == 0) {
        LOGF_WARNING("{:p} {:d} {:d} \n", reinterpret_cast<void*>(desc), surface->width, surface->height);
        __builtin_trap();
    }
    desc->width = surface->width;
    desc->height = surface->height;
    desc->format = surface->guestFormat;
    desc->type = 4; // D3DRTYPE_SURFACE
    // desc->multiSampleType = 0;
    if (surface->sampleCount == RenderSampleCount::COUNT_1) {
        desc->multiSampleType = 0;
    } else if (surface->sampleCount == RenderSampleCount::COUNT_2) {
        desc->multiSampleType = 1;
    } else {
        desc->multiSampleType = 2;
    }
    desc->multiSampleQuality = 0;
    desc->usage = 0;
}

static void GetVertexDeclaration(GuestVertexDeclaration* vertexDeclaration, GuestVertexElement* vertexElements, be<uint32_t>* count) 
{
    memcpy(vertexElements, vertexDeclaration->vertexElements.get(), vertexDeclaration->vertexElementCount * sizeof(GuestVertexElement));
    *count = vertexDeclaration->vertexElementCount;
}

static uint32_t HashVertexDeclaration(uint32_t vertexDeclaration) 
{
    // Vertex declarations are cached on host side, so the pointer itself can be used.
    return vertexDeclaration;
}

static const char *DeviceTypeName(RenderDeviceType type)
{
    switch (type) 
    {
    case RenderDeviceType::INTEGRATED:
        return "Integrated";
    case RenderDeviceType::DISCRETE:
        return "Discrete";
    case RenderDeviceType::VIRTUAL:
        return "Virtual";
    case RenderDeviceType::CPU:
        return "CPU";
    default:
        return "Unknown";
    }
}

static void DrawProfiler()
{
    bool toggleProfiler = SDL_GetKeyboardState(nullptr)[SDL_SCANCODE_F1] != 0;

    if (!g_profilerWasToggled && toggleProfiler)
    {
        g_profilerVisible = !g_profilerVisible;

        GameWindow::SetFullscreenCursorVisibility(App::s_isInit ? g_profilerVisible : true);
    }

    g_profilerWasToggled = toggleProfiler;

    if (!g_profilerVisible)
        return;


#define IMGUI_GENERIC_ROW(name, value, ...) \
    ImGui::TableNextColumn(); \
    ImGui::Text(name); \
    ImGui::TableNextColumn(); \
    ImGui::Text(value, __VA_ARGS__);

    if (ImGui::Begin("Profiler", &g_profilerVisible))
    {
        g_applicationValues[g_profilerValueIndex] = App::s_deltaTime * 1000.0;

        const double applicationAvg = std::accumulate(g_applicationValues, g_applicationValues + PROFILER_VALUE_COUNT, 0.0) / PROFILER_VALUE_COUNT;
        double gpuFrameAvg = g_gpuFrameProfiler.UpdateAndReturnAverage();
        double presentAvg = g_presentProfiler.UpdateAndReturnAverage();
        double frameFenceAvg = g_frameFenceProfiler.UpdateAndReturnAverage();
        double presentWaitAvg = g_presentWaitProfiler.UpdateAndReturnAverage();
        double swapChainAcquireAvg = g_swapChainAcquireProfiler.UpdateAndReturnAverage();

        if (ImGui::CollapsingHeader("Performance", ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (ImPlot::BeginPlot("Frame Time"))
            {
                ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, 20.0);
                ImPlot::SetupAxis(ImAxis_Y1, "ms", ImPlotAxisFlags_None);
                ImPlot::PlotLine<double>("Application", g_applicationValues, PROFILER_VALUE_COUNT, 1.0, 0.0, ImPlotLineFlags_None, g_profilerValueIndex);
                ImPlot::PlotLine<double>("GPU Frame", g_gpuFrameProfiler.values, PROFILER_VALUE_COUNT, 1.0, 0.0, ImPlotLineFlags_None, g_profilerValueIndex);
                ImPlot::PlotLine<double>("Present", g_presentProfiler.values, PROFILER_VALUE_COUNT, 1.0, 0.0, ImPlotLineFlags_None, g_profilerValueIndex);
                ImPlot::PlotLine<double>("Present Wait", g_presentWaitProfiler.values, PROFILER_VALUE_COUNT, 1.0, 0.0, ImPlotLineFlags_None, g_profilerValueIndex);
                ImPlot::PlotLine<double>("Frame Fence", g_frameFenceProfiler.values, PROFILER_VALUE_COUNT, 1.0, 0.0, ImPlotLineFlags_None, g_profilerValueIndex);
                ImPlot::PlotLine<double>("Swap Chain Acquire", g_swapChainAcquireProfiler.values, PROFILER_VALUE_COUNT, 1.0, 0.0, ImPlotLineFlags_None, g_profilerValueIndex);
                ImPlot::EndPlot();
            }

            g_profilerValueIndex = (g_profilerValueIndex + 1) % PROFILER_VALUE_COUNT;

            if (ImGui::BeginTable("Performance", 5))
            {
                ImGui::TableSetupColumn("Name");
                ImGui::TableSetupColumn("Current Time");
                ImGui::TableSetupColumn("Average Time");
                ImGui::TableSetupColumn("Current FPS");
                ImGui::TableSetupColumn("Average FPS");
                ImGui::TableHeadersRow();

                auto drawPerfRow = [](const char* name, double ms, double msAvg, bool showFPS = false, double fps = 0, double fpsAvg = 0)
                {
                    ImGui::TableNextColumn();
                    ImGui::Text("%s", name);
                    ImGui::TableNextColumn();
                    ImGui::Text("%g ms", ms);
                    ImGui::TableNextColumn();
                    ImGui::Text("%g ms", msAvg);
                    ImGui::TableNextColumn();

                    if (showFPS)
                        ImGui::Text("%g FPS", fps);

                    ImGui::TableNextColumn();

                    if (showFPS)
                        ImGui::Text("%g FPS", fpsAvg);
                };

                // -------- Name ---------------- Current Time --------------------------- Average Time -------- Current FPS ----------------------------- Average FPS ---------- //
                drawPerfRow("Application",        App::s_deltaTime * 1000.0,               applicationAvg, true, 1.0 / App::s_deltaTime,                   1000.0 / applicationAvg);
                drawPerfRow("GPU Frame",          g_gpuFrameProfiler.value.load(),         gpuFrameAvg,    true, 1000.0 / g_gpuFrameProfiler.value.load(), 1000.0 / gpuFrameAvg   );
                drawPerfRow("Present",            g_presentProfiler.value.load(),          presentAvg,     true, 1000.0 / g_presentProfiler.value.load(),  1000.0 / presentAvg    );
                drawPerfRow("Present Wait",       g_presentWaitProfiler.value.load(),      presentWaitAvg                                                                         );
                drawPerfRow("Frame Fence",        g_frameFenceProfiler.value.load(),       frameFenceAvg                                                                          );
                drawPerfRow("Swap Chain Acquire", g_swapChainAcquireProfiler.value.load(), swapChainAcquireAvg                                                                    );

                ImGui::EndTable();
            }

            ImGui::Separator();

            ImGui::Checkbox("Show FPS", &Config::ShowFPS.Value);
        }

        if (g_userHeap.heap != nullptr && g_userHeap.physicalHeap != nullptr)
        {
            if (ImGui::CollapsingHeader("Memory", ImGuiTreeNodeFlags_DefaultOpen))
            {
                O1HeapDiagnostics diagnostics, physicalDiagnostics;
                {
                    std::lock_guard lock(g_userHeap.mutex);
                    diagnostics = o1heapGetDiagnostics(g_userHeap.heap);
                }
                {
                    std::lock_guard lock(g_userHeap.physicalMutex);
                    physicalDiagnostics = o1heapGetDiagnostics(g_userHeap.physicalHeap);
                }

                if (ImGui::BeginTable("Memory", 2))
                {
                    IMGUI_GENERIC_ROW("Heap Allocated", "%d MB", int32_t(diagnostics.allocated / (1024 * 1024)));
                    IMGUI_GENERIC_ROW("Physical Heap Allocated", "%d MB", int32_t(diagnostics.allocated / (1024 * 1024)));

                    ImGui::EndTable();
                }
            }
        }

        if (ImGui::CollapsingHeader("GPU", ImGuiTreeNodeFlags_DefaultOpen))
        {
            std::string backend;

            switch (g_backend)
            {
                case Backend::VULKAN:
                    backend = "Vulkan";
                    break;

                case Backend::D3D12:
                    backend = "D3D12";
                    break;

                case Backend::METAL:
                    backend = "Metal";
                    break;
            }

            if (ImGui::BeginTable("GPU", 2))
            {
                IMGUI_GENERIC_ROW("API", "%s", backend.c_str());

                if (auto pSDLVideoDriver = SDL_GetCurrentVideoDriver())
                {
                    IMGUI_GENERIC_ROW("SDL Video Driver", "%s", pSDLVideoDriver);
                }

                IMGUI_GENERIC_ROW("Device", "%s", g_device->getDescription().name.c_str());
                IMGUI_GENERIC_ROW("Device Type", "%s", DeviceTypeName(g_device->getDescription().type));
                IMGUI_GENERIC_ROW("VRAM", "%.2f MiB", (double)(g_device->getDescription().dedicatedVideoMemory) / (1024.0 * 1024.0));
                IMGUI_GENERIC_ROW("GPU Waits", "%d", int32_t(g_waitForGPUCount));
                IMGUI_GENERIC_ROW("Buffer Uploads", "%d", int32_t(g_bufferUploadCount));

                IMGUI_GENERIC_ROW("Resolution", "%dx%d (%dx%d)",
                    Video::s_viewportWidth, Video::s_viewportHeight,
                    uint32_t(round(Video::s_viewportWidth * Config::ResolutionScale)),
                    uint32_t(round(Video::s_viewportHeight * Config::ResolutionScale)));

                ImGui::EndTable();
            }

            ImGui::Separator();

            if (ImGui::TreeNode("Devices"))
            {
                ImGui::Indent();

                if (ImGui::BeginTable("Devices", 2))
                {
                    auto deviceIndex = 0;

                    for (const auto& deviceName : g_interface->getDeviceNames())
                    {
                        ImGui::TableNextColumn();
                        ImGui::Text("Device #%d", deviceIndex++);
                        ImGui::TableNextColumn();
                        ImGui::Text("%s", deviceName.c_str());
                        ImGui::SameLine();
                    }

                    ImGui::EndTable();
                }

                ImGui::Unindent();
                ImGui::TreePop();
            }

            if (ImGui::TreeNode("Features"))
            {
                ImGui::Indent();

                if (ImGui::BeginTable("Features", 2))
                {
                    IMGUI_GENERIC_ROW("Dynamic Depth Bias", "%s", g_capabilities.dynamicDepthBias ? "Supported" : "Unsupported");
                    IMGUI_GENERIC_ROW("GPU Upload Heap", "%s", g_capabilities.gpuUploadHeap ? "Supported" : "Unsupported");
                    IMGUI_GENERIC_ROW("Hardware Resolve Modes", "%s", g_capabilities.resolveModes ? "Supported" : "Unsupported");
                    IMGUI_GENERIC_ROW("Present Wait", "%s", g_capabilities.presentWait ? "Supported" : "Unsupported");
                    IMGUI_GENERIC_ROW("Triangle Fan", "%s", g_capabilities.triangleFan ? "Supported" : "Unsupported");
                    IMGUI_GENERIC_ROW("Triangle Strip Workaround", "%s", g_triangleStripWorkaround ? "Enabled" : "Disabled");
                    IMGUI_GENERIC_ROW("UMA", "%s", g_capabilities.uma ? "Supported" : "Unsupported");

                    ImGui::EndTable();
                }

                ImGui::Unindent();
                ImGui::TreePop();
            }
        }
    }

#undef IMGUI_GENERIC_ROW

    ImGui::End();
}

static void DrawFPS()
{
    if (!Config::ShowFPS)
        return;

    double time = ImGui::GetTime();
    static double updateTime = time;
    static double fps = 0;
    static double totalDeltaTime = 0.0;
    static uint32_t totalDeltaCount = 0;

    totalDeltaTime += g_presentProfiler.value.load();
    totalDeltaCount++;

    if (time - updateTime >= 1.0f)
    {
        fps = 1000.0 / std::max(totalDeltaTime / double(totalDeltaCount), 1.0);
        updateTime = time;
        totalDeltaTime = 0.0;
        totalDeltaCount = 0;
    }

    auto drawList = ImGui::GetBackgroundDrawList();

    auto fmt = fmt::format("FPS: {:.2f}", fps);
    // 720p-relative sizes, like the rest of the UI.
    auto Scale = [](float size) { return size * float(Video::s_viewportHeight) / 720.0f; };
    auto font = ImGui::GetFont();
    auto fontSize = Scale(10);
    auto textSize = font->CalcTextSizeA(fontSize, FLT_MAX, 0, fmt.c_str());

    ImVec2 min = { Scale(40), Scale(30) };
    ImVec2 max = { min.x + std::max(Scale(75), textSize.x + Scale(10)), min.y + Scale(15) };
    ImVec2 textPos = { min.x + Scale(2), min.y + ((max.y - min.y) - textSize.y) / 2 + Scale(0.2f) };

    drawList->AddRectFilled(min, max, IM_COL32(0, 0, 0, 200));
    drawList->AddText(font, fontSize, textPos, IM_COL32_WHITE, fmt.c_str());
}

static void DrawImGui()
{
    ImGui_ImplSDL3_NewFrame();

    auto& io = ImGui::GetIO();
    io.DisplaySize = { float(Video::s_viewportWidth), float(Video::s_viewportHeight) };

    // ImGui doesn't know that we center the screen for specific aspect ratio
    // settings, which causes mouse events to not work correctly. To fix this, 
    // we can adjust the mouse events before ImGui processes them.
    uint32_t width = g_swapChain->getWidth();
    uint32_t height = g_swapChain->getHeight();
    float mousePosScaleX = float(width) / float(GameWindow::s_width);
    float mousePosScaleY = float(height) / float(GameWindow::s_height);
    float mousePosOffsetX = (width - Video::s_viewportWidth) / 2.0f;
    float mousePosOffsetY = (height - Video::s_viewportHeight) / 2.0f;
    for (int i = 0; i < io.Ctx->InputEventsQueue.Size; i++)
    {
        auto& e = io.Ctx->InputEventsQueue[i];
        if (e.Type == ImGuiInputEventType_MousePos)
        {
            if (e.MousePos.PosX != -FLT_MAX)
            {
                e.MousePos.PosX *= mousePosScaleX;
                e.MousePos.PosX -= mousePosOffsetX;
            }

            if (e.MousePos.PosY != -FLT_MAX)
            {
                e.MousePos.PosY *= mousePosScaleY;
                e.MousePos.PosY -= mousePosOffsetY;
            }
        }
    }

    ImGuiMenu::BeginFrame();
    ImGui::NewFrame();

    ResetImGuiCallbacks();

#ifdef ASYNC_PSO_DEBUG
    if (ImGui::Begin("Async PSO Stats"))
    {
        ImGui::Text("Pipelines Created In Render Thread: %d", g_pipelinesCreatedInRenderThread.load());
        ImGui::Text("Pipelines Created Asynchronously: %d", g_pipelinesCreatedAsynchronously.load());
        ImGui::Text("Pipelines Dropped: %d", g_pipelinesDropped.load());
        ImGui::Text("Pipelines Currently Compiling: %d", g_pipelinesCurrentlyCompiling.load());
        ImGui::Text("Compiling Pipeline Task Count: %d", g_compilingPipelineTaskCount.load());
        ImGui::Text("Pending Pipeline Task Count: %d", g_pendingPipelineTaskCount.load());

        std::lock_guard lock(g_debugMutex);
        ImGui::TextUnformatted(g_pipelineDebugText.c_str());
    }
    ImGui::End();
#endif

    assert(ImGui::GetBackgroundDrawList()->_ClipRectStack.Size == 1 && "Some clip rects were not removed from the stack!");

    DrawFPS();
    DrawProfiler();
    SettingsMenu::Draw(io.DisplaySize, 1.0f);
    CheatsMenu::Draw();
    ImGui::Render();

    auto drawData = ImGui::GetDrawData();
    if (drawData->CmdListsCount != 0)
    {
        RenderCommand cmd;
        cmd.type = RenderCommandType::DrawImGui;
        g_renderQueue.enqueue(cmd);
    }
}

static void SetFramebuffer(GuestSurface *renderTarget, GuestSurface *depthStencil, bool settingForClear);

// Set when the frame is presented from the Xenos bridge's surface (ProcExecuteCommandList copies
// it straight to the swap chain, so the backbuffer is never shown): imgui is drawn over the swap
// chain image after that copy instead.
static bool g_imGuiOverSwapChain;

// Records the imgui draw data into the bound framebuffer, its display at (offsetX, offsetY).
static void RecordImGui(int32_t offsetX, int32_t offsetY)
{
    auto& commandList = g_commandLists[g_frame];
    auto pipeline = g_imPipeline.get();

    commandList->setGraphicsPipelineLayout(g_imPipelineLayout.get());
    commandList->setPipeline(pipeline);
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
    commandList->setGraphicsDescriptorSet(g_samplerDescriptorSet.get(), 1);

    auto& drawData = *ImGui::GetDrawData();
    commandList->setViewports(RenderViewport(drawData.DisplayPos.x + float(offsetX), drawData.DisplayPos.y + float(offsetY), drawData.DisplaySize.x, drawData.DisplaySize.y));

    ImGuiPushConstants pushConstants{};
    pushConstants.displaySize = drawData.DisplaySize;
    pushConstants.inverseDisplaySize = { 1.0f / drawData.DisplaySize.x, 1.0f / drawData.DisplaySize.y };
    commandList->setGraphicsPushConstants(0, &pushConstants);

    size_t pushConstantRangeMin = ~0;
    size_t pushConstantRangeMax = 0;

    auto setPushConstants = [&](void* destination, const void* source, size_t size)
        {
            bool dirty = memcmp(destination, source, size) != 0;

            memcpy(destination, source, size);

            if (dirty)
            {
                size_t offset = reinterpret_cast<size_t>(destination) - reinterpret_cast<size_t>(&pushConstants);
                pushConstantRangeMin = std::min(pushConstantRangeMin, offset);
                pushConstantRangeMax = std::max(pushConstantRangeMax, offset + size);
            }
        };

    ImRect clipRect{};

    for (int i = 0; i < drawData.CmdListsCount; i++)
    {
        auto& drawList = drawData.CmdLists[i];

        auto vertexBufferAllocation = g_uploadAllocators[g_frame].allocate<false>(drawList->VtxBuffer.Data, drawList->VtxBuffer.Size * sizeof(ImDrawVert), alignof(ImDrawVert));
        auto indexBufferAllocation = g_uploadAllocators[g_frame].allocate<false>(drawList->IdxBuffer.Data, drawList->IdxBuffer.Size * sizeof(uint16_t), alignof(uint16_t));

        const RenderVertexBufferView vertexBufferView(vertexBufferAllocation.buffer->at(vertexBufferAllocation.offset), drawList->VtxBuffer.Size * sizeof(ImDrawVert));
        const RenderInputSlot inputSlot(0, sizeof(ImDrawVert));
        commandList->setVertexBuffers(0, &vertexBufferView, 1, &inputSlot);

        const RenderIndexBufferView indexBufferView(indexBufferAllocation.buffer->at(indexBufferAllocation.offset), drawList->IdxBuffer.Size * sizeof(uint16_t), RenderFormat::R16_UINT);
        commandList->setIndexBuffer(&indexBufferView);

        for (int j = 0; j < drawList->CmdBuffer.Size; j++)
        {
            auto& drawCmd = drawList->CmdBuffer[j];
            if (drawCmd.UserCallback != nullptr)
            {
                auto callbackData = reinterpret_cast<const ImGuiCallbackData*>(drawCmd.UserCallbackData);

                switch (static_cast<ImGuiCallback>(reinterpret_cast<size_t>(drawCmd.UserCallback)))
                {
                case ImGuiCallback::SetGradient:
                    setPushConstants(&pushConstants.boundsMin, &callbackData->setGradient, sizeof(callbackData->setGradient));
                    break;       
                case ImGuiCallback::SetShaderModifier:
                    setPushConstants(&pushConstants.shaderModifier, &callbackData->setShaderModifier, sizeof(callbackData->setShaderModifier));
                    break;
                case ImGuiCallback::SetOrigin:
                    setPushConstants(&pushConstants.origin, &callbackData->setOrigin, sizeof(callbackData->setOrigin));
                    break;
                case ImGuiCallback::SetScale:
                    setPushConstants(&pushConstants.scale, &callbackData->setScale, sizeof(callbackData->setScale));
                    break;       
                case ImGuiCallback::SetMarqueeFade:
                    setPushConstants(&pushConstants.boundsMin, &callbackData->setMarqueeFade, sizeof(callbackData->setMarqueeFade));
                    break;
                case ImGuiCallback::SetOutline:
                    setPushConstants(&pushConstants.outline, &callbackData->setOutline, sizeof(callbackData->setOutline));
                    break;
                case ImGuiCallback::SetProceduralOrigin:
                    setPushConstants(&pushConstants.proceduralOrigin, &callbackData->setProceduralOrigin, sizeof(callbackData->setProceduralOrigin));
                    break;
                case ImGuiCallback::SetAdditive:
                {
                    auto pipelineToSet = callbackData->setAdditive.enabled ? g_imAdditivePipeline.get() : g_imPipeline.get();
                    if (pipeline != pipelineToSet)
                    {
                        commandList->setPipeline(pipelineToSet);
                        pipeline = pipelineToSet;
                    }
                    break;
                }
                default:
                    assert(false && "Unknown ImGui callback type.");
                    break;
                }
            }
            else
            {
                if (drawCmd.ClipRect.z <= drawCmd.ClipRect.x || drawCmd.ClipRect.w <= drawCmd.ClipRect.y)
                    continue;

                auto texture = reinterpret_cast<GuestTexture*>(drawCmd.TextureId);
                uint32_t descriptorIndex = TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D;
                if (texture != nullptr)
                {
                    if (texture->layout != RenderTextureLayout::SHADER_READ)
                    {
                        commandList->barriers(RenderBarrierStage::GRAPHICS | RenderBarrierStage::COPY,
                            RenderTextureBarrier(texture->texture, RenderTextureLayout::SHADER_READ));

                        texture->layout = RenderTextureLayout::SHADER_READ;
                    }

                    descriptorIndex = texture->descriptorIndex;

                    setPushConstants(&pushConstants.texture2DDescriptorIndex, &descriptorIndex, sizeof(descriptorIndex));
                }

                if (pushConstantRangeMin < pushConstantRangeMax)
                {
                    commandList->setGraphicsPushConstants(0, reinterpret_cast<const uint8_t*>(&pushConstants) + pushConstantRangeMin, pushConstantRangeMin, pushConstantRangeMax - pushConstantRangeMin);
                    pushConstantRangeMin = ~0;
                    pushConstantRangeMax = 0;
                }

                if (memcmp(&clipRect, &drawCmd.ClipRect, sizeof(clipRect)) != 0)
                {
                    commandList->setScissors(RenderRect(int32_t(drawCmd.ClipRect.x) + offsetX, int32_t(drawCmd.ClipRect.y) + offsetY,
                        int32_t(drawCmd.ClipRect.z) + offsetX, int32_t(drawCmd.ClipRect.w) + offsetY));
                    clipRect = drawCmd.ClipRect;
                }

                commandList->drawIndexedInstanced(drawCmd.ElemCount, 1, drawCmd.IdxOffset, drawCmd.VtxOffset, 0);
            }
        }
    }
}

static void ProcDrawImGui(const RenderCommand& cmd)
{
    if (XenosBridge::g_presentSurface != nullptr)
    {
        g_imGuiOverSwapChain = true;
        return;
    }

    // Make sure the backbuffer is the current target.
    AddBarrier(g_backBuffer, RenderTextureLayout::COLOR_WRITE);
    FlushBarriers();
    SetFramebuffer(g_backBuffer, nullptr, false);
    RecordImGui(0, 0);
}

// We have to check for this to properly handle the following situation:
// 1. Wait on swap chain.
// 2. Create loading thread.
// 3. Loading thread also waits on swap chain.
// 4. Loading thread presents and quits.
// 5. After the loading thread quits, application also presents.
static bool g_pendingWaitOnSwapChain = true;

void Video::WaitOnSwapChain()
{
    if (g_pendingWaitOnSwapChain)
    {
        if (g_swapChainValid && !UsePresentThread())
        {
            g_presentWaitProfiler.Begin();
            g_swapChain->wait();
            g_presentWaitProfiler.End();
        }

        g_pendingWaitOnSwapChain = false;
    }
}

static bool g_shouldPrecompilePipelines;
static std::atomic<bool> g_executedCommandList;

void Video::Present() 
{
    static uint32_t s_presentCount = 0;
    ++s_presentCount;
    DisplaySync::Timeline("present", s_presentCount);
    if (s_presentCount <= 5 || (s_presentCount % 600) == 0)
    {
        LOGF_WARNING("Video::Present called #{} (swapChainValid={})", s_presentCount, g_swapChainValid);
    }

    g_readyForCommands = false;

    // Debug clear for frames the command processor does not present (its frontbuffer is the
    // bound render target, so it must not be cleared here).
    if (!XenosBridge::g_presenting)
    {
        RenderCommand clearCmd;
        clearCmd.type = RenderCommandType::Clear;
        clearCmd.clear.flags = D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL;
        clearCmd.clear.color[0] = 0.0f;   // R - dark blue
        clearCmd.clear.color[1] = 0.05f;  // G
        clearCmd.clear.color[2] = 0.15f;  // B
        clearCmd.clear.color[3] = 1.0f;   // A
        clearCmd.clear.z = 1.0f;
        clearCmd.clear.stencil = 0;
        g_renderQueue.enqueue(clearCmd);
    }

    RenderCommand cmd;
    cmd.type = RenderCommandType::ExecutePendingStretchRectCommands;
    g_renderQueue.enqueue(cmd);

    DrawImGui();

    cmd.type = RenderCommandType::ExecuteCommandList;
    g_renderQueue.enqueue(cmd);

    // All the shaders are available at this point. We can precompile embedded PSOs then.
    if (g_shouldPrecompilePipelines)
    {
//        EnqueuePipelineTask(PipelineTaskType::PrecompilePipelines, {});
        g_shouldPrecompilePipelines = false;
    }

    // Frame timing stats (logged every 300 presents): render thread recording wait, swap chain
    // wait, previous-frame GPU fence wait and GPU frame time from the timestamp queries.
    static double s_recordWaitMs = 0, s_swapWaitMs = 0, s_fenceWaitMs = 0, s_presentThreadWaitMs = 0, s_gpuMs = 0, s_gpuMaxMs = 0;
    static uint32_t s_statFrames = 0;
    auto statStart = std::chrono::steady_clock::now();
    auto msSince = [](std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); };

    g_executedCommandList.wait(false);
    g_executedCommandList = false;
    s_recordWaitMs += msSince(statStart);

    if (g_swapChainValid)
    {
        // The present thread paces presents to the display itself.
        if (g_pendingWaitOnSwapChain && !UsePresentThread())
        {
            statStart = std::chrono::steady_clock::now();
            g_presentWaitProfiler.Begin();
            g_swapChain->wait(); // Never gonna happen outside loading threads as explained above.
            g_presentWaitProfiler.End();
            s_swapWaitMs += msSince(statStart);
        }

        if (UsePresentThread())
            QueuePresent(g_backBufferIndex, g_presentSlot, g_commandListStates[g_frame]);
        else
            g_swapChainValid = PresentFrame(g_backBufferIndex, g_presentSlot);

        g_presentSlot = (g_presentSlot + 1) % NUM_PRESENT_SLOTS;
    }

    g_pendingWaitOnSwapChain = true;

    g_frame = g_nextFrame;
    g_nextFrame = (g_frame + 1) % NUM_FRAMES;

    // The next frame reuses the present slot of the present MAX_QUEUED_PRESENTS + 1 back, which
    // must be out; that also leaves at most MAX_QUEUED_PRESENTS images waiting when the next one
    // is acquired. Normally long done: the frame slot's GPU fence below is the real wait.
    if (g_presentSerial > MAX_QUEUED_PRESENTS)
    {
        statStart = std::chrono::steady_clock::now();
        WaitForPresents(g_presentSerial - MAX_QUEUED_PRESENTS);
        s_presentThreadWaitMs += msSince(statStart);
    }

    if (g_commandListStates[g_frame])
    {
        statStart = std::chrono::steady_clock::now();
        g_frameFenceProfiler.Begin();
        g_queue->waitForCommandFence(g_commandFences[g_frame].get());
        g_frameFenceProfiler.End();
        s_fenceWaitMs += msSince(statStart);
        g_commandListStates[g_frame] = false;

        // Update the GPU profiler with the results from the timestamps of the frame.
        g_queryPools[g_frame]->queryResults();
        const uint64_t *frameTimestamps = g_queryPools[g_frame]->getResults();
        g_gpuFrameProfiler.Set(double(frameTimestamps[1] - frameTimestamps[0]) / 1000000.0);

        if (g_profileRecorded && g_profileSlot == int32_t(g_frame))
        {
            g_profileRecorded = false;
            g_profileSlot = -1;
            g_profilePool->queryResults();
            const uint64_t* t = g_profilePool->getResults();
            if (g_profileDraws.empty())
            {
                for (size_t i = 0; i + 1 < g_profileLabels.size(); i++)
                    LOGF_IMPL(Utility, "Video", "gpu pass {:3}: {:7.3f} ms  {}", i, double(t[i + 1] - t[i]) / 1000000.0, g_profileLabels[i]);
            }
            else
            {
                // Passes: from their framebuffer change to the next one, draws included.
                std::vector<double> drawMs(g_profileLabels.size(), -1.0);
                for (const auto& draw : g_profileDraws)
                    drawMs[draw.query] = double(t[draw.query] - t[draw.query - 1]) / 1000000.0;
                double passMs = 0.0;
                size_t passStart = 0, passDraws = 0;
                struct Total { double ms = 0.0, maxMs = 0.0; uint32_t draws = 0; uint64_t count = 0; };
                std::map<std::pair<size_t, std::string>, Total> perShader; // by pass, shader pair
                std::map<std::string, Total> frameShader;
                size_t pass = 0;
                for (size_t i = 0; i + 1 < g_profileLabels.size(); i++)
                {
                    if (drawMs[i] < 0.0 && i > 0)
                    {
                        if (passMs >= 0.05)
                            LOGF_IMPL(Utility, "Video", "gpu pass {:3}: {:7.3f} ms  {} draws  {}", pass, passMs, passDraws, g_profileLabels[passStart]);
                        passMs = 0.0; passDraws = 0; passStart = i; ++pass;
                    }
                    passMs += double(t[i + 1] - t[i]) / 1000000.0;
                    if (drawMs[i + 1] >= 0.0)
                        ++passDraws;
                }
                if (passMs >= 0.05)
                    LOGF_IMPL(Utility, "Video", "gpu pass {:3}: {:7.3f} ms  {} draws  {}", pass, passMs, passDraws, g_profileLabels[passStart]);
                pass = 0;
                size_t next = 0;
                for (size_t i = 1; i < g_profileLabels.size(); i++)
                {
                    if (drawMs[i] < 0.0)
                    {
                        ++pass;
                        continue;
                    }
                    while (g_profileDraws[next].query != i)
                        ++next;
                    const auto& draw = g_profileDraws[next];
                    const std::string key = fmt::format("{}|{}", draw.vs, draw.ps);
                    for (Total* total : { &perShader[{ pass, key }], &frameShader[key] })
                    {
                        total->ms += drawMs[i];
                        total->maxMs = std::max(total->maxMs, drawMs[i]);
                        ++total->draws;
                        total->count += draw.count;
                    }
                }
                std::vector<std::pair<double, std::string>> lines;
                for (const auto& [key, total] : frameShader)
                    lines.push_back({ total.ms, fmt::format("{:7.3f} ms  {:4} draws  {:8} indices  max {:.3f}  {}", total.ms, total.draws, total.count, total.maxMs, key) });
                std::sort(lines.rbegin(), lines.rend());
                for (size_t i = 0; i < std::min<size_t>(lines.size(), 40); i++)
                    LOGF_IMPL(Utility, "Video", "gpu shader {}", lines[i].second);
                lines.clear();
                for (const auto& [key, total] : perShader)
                    lines.push_back({ total.ms, fmt::format("pass {:3} {:7.3f} ms  {:4} draws  {:8} indices  max {:.3f}  {}", key.first, total.ms, total.draws, total.count, total.maxMs, key.second) });
                std::sort(lines.rbegin(), lines.rend());
                for (size_t i = 0; i < std::min<size_t>(lines.size(), 40); i++)
                    LOGF_IMPL(Utility, "Video", "gpu pass shader {}", lines[i].second);
                g_profileDraws.clear();
            }
            LOGF_IMPL(Utility, "Video", "gpu profile total {:.3f} ms over {} passes", double(t[g_profileLabels.size() - 1] - t[0]) / 1000000.0, g_profileLabels.size() - 1);
        }
        s_gpuMs += g_gpuFrameProfiler.value.load();
        s_gpuMaxMs = std::max(s_gpuMaxMs, g_gpuFrameProfiler.value.load());
    }
    // Present-to-present intervals: the frame times the player sees (stutter shows in the tail).
    static std::array<float, 300> s_intervals;
    static auto s_lastPresent = std::chrono::steady_clock::now();
    {
        const auto presentNow = std::chrono::steady_clock::now();
        s_intervals[s_statFrames] = float(std::chrono::duration<double, std::milli>(presentNow - s_lastPresent).count());
        s_lastPresent = presentNow;
    }
    if (++s_statFrames == 300)
    {
        std::array<float, 300> sorted = s_intervals;
        std::sort(sorted.begin(), sorted.end());
        float sum = 0;
        for (float v : sorted) sum += v;
        LOGF_IMPL(Utility, "Video", "frame stats (avg ms over 300): frame {:.2f} (p50 {:.1f} p95 {:.1f} p99 {:.1f} max {:.1f}), gpu {:.2f} (max {:.2f}), wait for render thread {:.2f}, swap chain wait {:.2f}, gpu fence wait {:.2f}, present thread wait {:.2f}",
            sum / 300, sorted[150], sorted[284], sorted[296], sorted[299],
            s_gpuMs / 300, s_gpuMaxMs, s_recordWaitMs / 300, s_swapWaitMs / 300, s_fenceWaitMs / 300, s_presentThreadWaitMs / 300);
        const auto& c = g_renderCounters;
        LOGF_IMPL(Utility, "Video", "per frame: {} draws flushed, {} framebuffer changes, {} pipeline binds, {} vs / {} ps / {} shared constant uploads ({} / {} KB byte-swapped), {} vertex / {} index buffer binds",
            c.flushes / 300, c.framebufferChanges / 300, c.pipelineBinds / 300, c.vsUploads / 300, c.psUploads / 300, c.sharedUploads / 300,
            c.vsSwapBytes / 300 / 1024, c.psSwapBytes / 300 / 1024,
            c.vertexBinds / 300, c.indexBinds / 300);
        if (const uint32_t creates = g_pipelineCreates.exchange(0))
        {
            LOGF_IMPL(Utility, "Video", "pipelines: {} new ({} precompiled), {} total, {:.1f} ms on the render thread, longest {:.1f} ms",
                creates, g_pipelinesPrecompiledUsed.exchange(0), g_pipelinesTotal.load(), g_pipelineCreateNs.exchange(0) / 1e6, g_pipelineCreateMaxNs.exchange(0) / 1e6);
        }
        g_renderCounters = {};
        s_recordWaitMs = s_swapWaitMs = s_fenceWaitMs = s_presentThreadWaitMs = s_gpuMs = s_gpuMaxMs = 0;
        s_statFrames = 0;
    }

    g_dirtyStates = DirtyStates(true);
    g_uploadAllocators[g_frame].reset();
    g_intermediaryUploadAllocator.reset();
    g_triangleFanIndexData.reset();
    g_quadIndexData.reset();

    CheckSwapChain(false);

    cmd.type = RenderCommandType::BeginCommandList;
    g_renderQueue.enqueue(cmd);

    // The game is locked to the vblank (60 Hz or the display's, gpu/display_sync.h), so 60 needs
    // no host limit; higher settings from older configs mean 60.
    if (const int32_t fps = std::clamp(Config::FPS.Value, FPS_MIN, FPS_MAX); fps < 60)
    {
        using namespace std::chrono_literals;

        static std::chrono::steady_clock::time_point s_next;

        auto now = std::chrono::steady_clock::now();

        if (now < s_next)
        {
            std::this_thread::sleep_for(std::chrono::floor<std::chrono::milliseconds>(s_next - now - 2ms));

            while ((now = std::chrono::steady_clock::now()) < s_next)
                std::this_thread::yield();
        }
        else
        {
            s_next = now;
        }

        s_next += 1000000000ns / fps;
    }

    g_presentProfiler.Reset();
}

static void PresentCompileProgress(const char* label, uint32_t done, uint32_t total);
static void FinishCompileProgress();
static void LoadPipelineCache();
static void SavePipelineCache();
static bool WantShaderLibraries();
static bool WantBlockingRecordedCompile();
static void PrecompileRecordedPipelines(bool startWorkers);
static void WaitForRecordedPipelines(const char* label);
static void CompileShaderLibraries();

static std::atomic<size_t> g_recordedNext{ 0 };
static std::atomic<size_t> g_recordedCompiled{ 0 };
static std::atomic<uint32_t> g_recordedRunning{ 0 };

void Video::StartPipelinePrecompilation()
{
    LoadPipelineCache();
    g_useShaderLibraries = WantShaderLibraries();
    // Shader libraries have to exist before recorded pipelines are linked, so that compile waits.
    PrecompileRecordedPipelines(!g_useShaderLibraries);
    if (g_useShaderLibraries)
    {
        CompileShaderLibraries();
        PrecompileRecordedPipelines(true);
        WaitForRecordedPipelines("Linking pipelines");
        SavePipelineCache();
        FinishCompileProgress();
    }
    else if (WantBlockingRecordedCompile())
    {
        WaitForRecordedPipelines("Compiling pipelines");
        SavePipelineCache();
        FinishCompileProgress();
    }
}

static void SetRootDescriptor(const UploadAllocation& allocation, size_t index)
{
    auto& commandList = g_commandLists[g_frame];

    if (g_backend != Backend::D3D12)
        commandList->setGraphicsPushConstants(0, &allocation.deviceAddress, 8 * index, 8);
    else
        commandList->setGraphicsRootDescriptor(allocation.buffer->at(allocation.offset), index);
}

static void ProcExecuteCommandList(const RenderCommand& cmd)
{    
    struct ResetImGui { ~ResetImGui() { g_imGuiOverSwapChain = false; } } resetImGui;

    auto &sceneList = g_commandLists[g_frame];
    sceneList->writeTimestamp(g_queryPools[g_frame].get(), 1);
    if (g_profilePool != nullptr && g_renderFrameIndex == ProfileFrame())
    {
        // Every query must be written for the pool's results to become available.
        for (uint32_t i = uint32_t(g_profileLabels.size()); i < kProfileQueries; i++)
            sceneList->writeTimestamp(g_profilePool.get(), i);
        g_profileLabels.push_back("frame end");
        g_profileSlot = int32_t(g_frame);
        g_profileRecorded = true;
    }
    sceneList->end();
#ifdef RELIBERTY_DEBUG_TOOLS
    MaybeTriggerRenderDocCapture();
#endif
    ++g_renderFrameIndex;

    if (!g_swapChainValid)
    {
        g_queue->executeCommandLists(sceneList.get(), g_commandFences[g_frame].get());
        g_commandListStates[g_frame] = true;
        g_executedCommandList = true;
        g_executedCommandList.notify_one();
        return;
    }

    // The scene goes to the GPU before the swap chain image is acquired: the acquire waits until
    // the display hands an image back (under gamescope, until the previous frame has been
    // presented). Acquiring it for the next frame at the end of Present() chained the command
    // processor, and with it the game, to the previous frame's release, so the GPU idled while
    // the next frame was built; a missed refresh then downclocked the GPU and stuck at 40 fps.
    // Only the blit into the image (and ImGui over it) waits for the acquire now.
    g_queue->executeCommandLists(sceneList.get());
    DisplaySync::Timeline("submit", g_renderFrameIndex);
    DisplaySync::Timeline("parts", g_frameSubmits + 1);

    g_swapChainAcquireProfiler.Begin();
    g_swapChainValid = AcquireBackBuffer();
    g_swapChainAcquireProfiler.End();
    DisplaySync::Timeline("acquired", g_renderFrameIndex);

    // The blit list stands in for the frame's list while it is recorded (SetRootDescriptor,
    // RecordImGui and the barrier helpers record into g_commandLists[g_frame]).
    std::swap(g_commandLists[g_frame], g_presentCommandLists[g_frame]);
    auto &commandList = g_commandLists[g_frame];
    commandList->begin();
    commandList->setGraphicsPipelineLayout(g_pipelineLayout.get());
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 1);
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 2);
    commandList->setGraphicsDescriptorSet(g_samplerDescriptorSet.get(), 3);
    commandList->setGraphicsDescriptorSet(g_conditionalSurveyDescriptorSet.get(), 4);

    if (g_swapChainValid)
    {
        auto swapChainTexture = g_swapChain->getTexture(g_backBufferIndex);
        if (g_backBuffer->texture == g_intermediaryBackBufferTexture.get() || XenosBridge::g_presentSurface != nullptr)
        {
            struct
            {
                float gamma;
                uint32_t textureDescriptorIndex;

                int32_t viewportOffsetX;
                int32_t viewportOffsetY;
                int32_t viewportWidth;
                int32_t viewportHeight;

                int32_t contentWidth;   // presented region of the texture (0: all of it)
                int32_t contentHeight;

                uint32_t useGammaRamp;  // apply the guest's display gamma ramp (DC_LUT)
                uint32_t gammaRamp[256];
                uint32_t smoothScaling; // bilinear instead of nearest when the image is resized
            } constants;
            static_assert(offsetof(decltype(constants), smoothScaling) == 1060);

            // The game's display gamma ramp (what the 360 applies on scanout) replaces the default
            // curve when the game programmed one (Config::DisplayGammaRamp = false: old curve). The
            // Brightness setting still bends it.
            const bool s_noGammaRamp = !Config::DisplayGammaRamp;
            constants.useGammaRamp = !s_noGammaRamp && GpuCP::GetGammaRamp(constants.gammaRamp) ? 1 : 0;
            constants.gamma = constants.useGammaRamp ? 1.0f : 0.85f;

            float offset = (Config::Brightness - 0.5f) * 1.2f;

            constants.gamma = 1.0f / std::clamp(constants.gamma + offset, 0.1f, 4.0f);
            constants.textureDescriptorIndex = XenosBridge::g_presentSurface != nullptr ?
                XenosBridge::g_presentSurface->descriptorIndex : g_intermediaryBackBufferTextureDescriptorIndex;

            constants.viewportOffsetX = (int32_t(g_swapChain->getWidth()) - int32_t(Video::s_viewportWidth)) / 2;
            constants.viewportOffsetY = (int32_t(g_swapChain->getHeight()) - int32_t(Video::s_viewportHeight)) / 2;
            constants.viewportWidth = Video::s_viewportWidth;
            constants.viewportHeight = Video::s_viewportHeight;
            // The frontbuffer region in host texels (EDRAM surfaces are rendered at the internal scale).
            constants.contentWidth = XenosBridge::g_presentSurface != nullptr ? int32_t(XenosBridge::g_presentWidth * XenosBridge::g_presentSurface->scale) : 0;
            constants.contentHeight = XenosBridge::g_presentSurface != nullptr ? int32_t(XenosBridge::g_presentHeight * XenosBridge::g_presentSurface->scale) : 0;
            constants.smoothScaling = Config::SmoothScaling ? 1 : 0;

            auto &framebuffer = g_backBuffer->framebuffers[swapChainTexture];
            if (!framebuffer)
            {
                RenderFramebufferDesc desc;
                desc.colorAttachments = const_cast<const RenderTexture **>(&swapChainTexture);
                desc.colorAttachmentsCount = 1;
                framebuffer = g_device->createFramebuffer(desc);
            }

            RenderTextureBarrier srcBarriers[] =
            {
                RenderTextureBarrier(XenosBridge::g_presentSurface != nullptr ? XenosBridge::g_presentSurface->texture : g_intermediaryBackBufferTexture.get(), RenderTextureLayout::SHADER_READ),
                RenderTextureBarrier(swapChainTexture, RenderTextureLayout::COLOR_WRITE)
            };

            commandList->barriers(RenderBarrierStage::GRAPHICS, srcBarriers, std::size(srcBarriers));
            commandList->setGraphicsPipelineLayout(g_pipelineLayout.get());
            commandList->setPipeline(g_gammaCorrectionPipeline.get());
            commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
            SetRootDescriptor(g_uploadAllocators[g_frame].allocate<false>(&constants, sizeof(constants), 0x100), 2);
            commandList->setFramebuffer(framebuffer.get());
            commandList->setViewports(RenderViewport(0.0f, 0.0f, g_swapChain->getWidth(), g_swapChain->getHeight()));
            commandList->setScissors(RenderRect(0, 0, g_swapChain->getWidth(), g_swapChain->getHeight()));
            commandList->drawInstanced(6, 1, 0, 0);
            if (g_imGuiOverSwapChain)
                RecordImGui(constants.viewportOffsetX, constants.viewportOffsetY);
            commandList->barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(swapChainTexture, RenderTextureLayout::PRESENT));
        }
        else
        {
            AddBarrier(g_backBuffer, RenderTextureLayout::PRESENT);
            FlushBarriers();
        }
    }

    commandList->end();

    if (g_swapChainValid)
    {
        const RenderCommandList *commandLists[] = { commandList.get() };
        RenderCommandSemaphore *waitSemaphores[] = { g_acquireSemaphores[g_frame].get() };
        RenderCommandSemaphore *signalSemaphores[] = { g_renderSemaphores[g_presentSlot].get() };

        g_queue->executeCommandLists(
            commandLists, std::size(commandLists),
            waitSemaphores, std::size(waitSemaphores),
            signalSemaphores, std::size(signalSemaphores),
            g_commandFences[g_frame].get());

        if (UsePresentThread())
            SignalPresentFence(g_presentFences[g_presentSlot].get());
    }
    else
    {
        g_queue->executeCommandLists(commandList.get(), g_commandFences[g_frame].get());
    }
    std::swap(g_commandLists[g_frame], g_presentCommandLists[g_frame]);

    g_commandListStates[g_frame] = true;

    g_executedCommandList = true;
    g_executedCommandList.notify_one();
}

// A frame submitted as one job keeps the GPU to itself until it ends: the kernel schedules jobs
// whole, so the compositor's work waits behind it. gamescope (HDR or scaled output) composites
// every refresh and under the full frame finished 8-9 ms late instead of 2.4, missing every other
// refresh (frames shown 1/2/3 refreshes; with its 60 fps limiter the game fell to 40). The frame
// is now sent in parts of g_submitSplitDraws draws (live file submit_split, 0 = one job).
static std::atomic<uint32_t> g_submitSplitDraws{ 200 };
static uint32_t g_drawsSinceSubmit = 0;
static std::vector<std::unique_ptr<RenderCommandList>> g_splitCommandLists[NUM_FRAMES];
static uint32_t g_splitCommandListsUsed[NUM_FRAMES];

// Sends the frame's commands so far to the GPU and continues the frame in another command list
// (render thread, between draws). The lists of a frame slot are all done when its fence is.
static void SplitSubmit()
{
    auto& commandList = g_commandLists[g_frame];
    commandList->end();
    g_queue->executeCommandLists(commandList.get());
    ++g_frameSubmits;

    auto& pool = g_splitCommandLists[g_frame];
    uint32_t& used = g_splitCommandListsUsed[g_frame];
    if (used == pool.size())
        pool.push_back(g_queue->createCommandList());
    std::swap(commandList, pool[used++]);

    commandList->begin();
    commandList->setGraphicsPipelineLayout(g_pipelineLayout.get());
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 1);
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 2);
    commandList->setGraphicsDescriptorSet(g_samplerDescriptorSet.get(), 3);
    commandList->setGraphicsDescriptorSet(g_conditionalSurveyDescriptorSet.get(), 4);
    g_dirtyStates = DirtyStates(true);
    g_framebuffer = nullptr;
    g_drawsSinceSubmit = 0;
}

static void MaybeSplitSubmit()
{
    const uint32_t splitDraws = g_submitSplitDraws.load(std::memory_order_relaxed);
    if (splitDraws != 0 && ++g_drawsSinceSubmit >= splitDraws)
        SplitSubmit();
}

static void ProcBeginCommandList(const RenderCommand& cmd)
{
    DestructTempResources();
    g_splitCommandListsUsed[g_frame] = 0;
    g_drawsSinceSubmit = 0;
    g_frameSubmits = 0;
    BeginCommandList();
}

static GuestSurface* GetBackBuffer() 
{
    g_backBuffer->AddRef();
    return g_backBuffer;
}

static GuestSurface* GetDepthStencil() 
{
    g_depthStencil->AddRef();
    return g_depthStencil;
}

void Video::ComputeViewportDimensions()
{
    uint32_t width = g_swapChain->getWidth();
    uint32_t height = g_swapChain->getHeight();
    float aspectRatio = float(width) / float(height);

    switch (Config::AspectRatio)
    {
        case EAspectRatio::Fit:
        {
            if (aspectRatio > WIDE_ASPECT_RATIO)
            {
                s_viewportWidth = height * 16 / 9;
                s_viewportHeight = height;
            }
            else
            {
                s_viewportWidth = width;
                s_viewportHeight = width * 9 / 16;
            }

            break;
        }

        default:
            s_viewportWidth = width;
            s_viewportHeight = height;
            break;
    }

    AspectRatioPatches::ComputeOffsets();
}

static RenderFormat ConvertFormat(uint32_t format)
{
    switch (format)
    {
    case D3DFMT_A16B16G16R16F:
    case D3DFMT_A16B16G16R16F_2:
    case D3DFMT_A16B16G16R16F_EXPAND:
        return RenderFormat::R16G16B16A16_FLOAT;
    case D3DFMT_LIN_A8R8G8B8:
        return RenderFormat::B8G8R8A8_UNORM;
    case D3DFMT_A8B8G8R8:
    case D3DFMT_A8R8G8B8:
    case D3DFMT_X8R8G8B8:
    case D3DFMT_LE_X8R8G8B8:
        return RenderFormat::R8G8B8A8_UNORM;
    case D3DFMT_R32F:
        return RenderFormat::R32_FLOAT;
    case D3DFMT_D24FS8:
    case D3DFMT_D24S8:
        return RenderFormat::D32_FLOAT_S8_UINT;
    case D3DFMT_G16R16F:
    case D3DFMT_G16R16F_2:
        return RenderFormat::R16G16_FLOAT;
    case D3DFMT_INDEX16:
        return RenderFormat::R16_UINT;
    case D3DFMT_INDEX32:
        return RenderFormat::R32_UINT;
    case D3DFMT_A8:
    case D3DFMT_L8:
    case D3DFMT_L8_2:
        return RenderFormat::R8_UNORM;
    case D3DFMT_DXT1:
        return RenderFormat::BC1_UNORM;
    case D3DFMT_DXT4:
        return RenderFormat::BC3_UNORM;
    default:
        // GTA IV uses some non-standard format codes, return a safe default
        LOGF_WARNING("Unknown format {:#x} - using RGBA8 fallback\n", format);
        return RenderFormat::R8G8B8A8_UNORM;
    }
}

static GuestTexture* CreateTexture(uint32_t width, uint32_t height, uint32_t depth, uint32_t levels, uint32_t usage, uint32_t format, uint32_t pool, uint32_t type) 
{
    ResourceType resourceType;

    switch (type)
    {
    case 17:
        resourceType = ResourceType::VolumeTexture;
        break;
    case 19:
        resourceType = ResourceType::ArrayTexture;
        break;
    default:
        resourceType = ResourceType::Texture;
        break;
    }

    const auto texture = g_userHeap.AllocPhysical<GuestTexture>(resourceType);

    RenderTextureDesc desc;
    desc.dimension = texture->type == ResourceType::VolumeTexture ? RenderTextureDimension::TEXTURE_3D : RenderTextureDimension::TEXTURE_2D;
    desc.width = width;
    desc.height = height;
    desc.mipLevels = levels;
    desc.format = ConvertFormat(format);

    if (texture->type == ResourceType::ArrayTexture) {
        desc.arraySize = depth;
        desc.depth = 1;
    } else {
        desc.depth = depth;
        desc.arraySize = 1;
    }

    if (RenderFormatIsDepth(desc.format))
        desc.flags = RenderTextureFlag::DEPTH_TARGET;
    else if (usage != 0)
        desc.flags = RenderTextureFlag::RENDER_TARGET;
    else
        desc.flags = RenderTextureFlag::NONE;

    texture->textureHolder = g_device->createTexture(desc);
    texture->texture = texture->textureHolder.get();

    RenderTextureViewDesc viewDesc;
    viewDesc.format = desc.format;
    viewDesc.dimension = texture->type == ResourceType::VolumeTexture ? RenderTextureViewDimension::TEXTURE_3D : RenderTextureViewDimension::TEXTURE_2D;
    viewDesc.mipLevels = levels;

    switch (format)
    {
    case D3DFMT_D24FS8:
    case D3DFMT_D24S8:
    case D3DFMT_L8:
    case D3DFMT_L8_2:
        viewDesc.componentMapping = RenderComponentMapping(RenderSwizzle::R, RenderSwizzle::R, RenderSwizzle::R, RenderSwizzle::ONE);
        break;

    case D3DFMT_X8R8G8B8:
        viewDesc.componentMapping = RenderComponentMapping(RenderSwizzle::G, RenderSwizzle::B, RenderSwizzle::A, RenderSwizzle::ONE);
        break;
    }

    texture->textureView = texture->texture->createTextureView(viewDesc);

    texture->width = width;
    texture->height = height;
    texture->depth = depth;
    texture->format = desc.format;
    texture->mipLevels = viewDesc.mipLevels;
    texture->viewDimension = viewDesc.dimension;
    texture->descriptorIndex = g_textureDescriptorAllocator.allocate();

    g_textureDescriptorSet->setTexture(texture->descriptorIndex, texture->texture, RenderTextureLayout::SHADER_READ, texture->textureView.get());
   
#ifdef _DEBUG 
    texture->texture->setName(fmt::format("Texture {:X}", g_memory.MapVirtual(texture)));
#endif
    // printf("CreateTexture: w: %d, h: %d, depth: %d, levels: %d, usage: %d, format: %d, pool: %d, type: %d - %x\n", width, height, depth, levels, usage, format, pool, type, texture);
    return texture;
}

static RenderHeapType GetBufferHeapType()
{
    return g_capabilities.gpuUploadHeap ? RenderHeapType::GPU_UPLOAD : RenderHeapType::DEFAULT;
}

static GuestBuffer* CreateVertexBuffer(uint32_t length) 
{
    auto buffer = g_userHeap.AllocPhysical<GuestBuffer>(ResourceType::VertexBuffer);
    buffer->buffer = g_device->createBuffer(RenderBufferDesc::VertexBuffer(length, GetBufferHeapType(), RenderBufferFlag::INDEX));
    buffer->dataSize = length;
#ifdef _DEBUG 
    buffer->buffer->setName(fmt::format("Vertex Buffer {:X}", g_memory.MapVirtual(buffer)));
#endif
    return buffer;
}

static GuestBuffer* CreateIndexBuffer(uint32_t length, uint32_t, uint32_t format)
{
    auto buffer = g_userHeap.AllocPhysical<GuestBuffer>(ResourceType::IndexBuffer);
    buffer->buffer = g_device->createBuffer(RenderBufferDesc::IndexBuffer(length, GetBufferHeapType()));
    buffer->dataSize = length;
    buffer->format = ConvertFormat(format);
    buffer->guestFormat = format;
#ifdef _DEBUG 
    buffer->buffer->setName(fmt::format("Index Buffer {:X}", g_memory.MapVirtual(buffer)));
#endif
    return buffer;
}

static std::vector<std::pair<GuestSurface*, uint32_t>> g_surfaceCache;

// TODO: Singleplayer (possibly) uses the same memory location in EDRAM for HDR and FB0 surfaces,
// so we just remember who was created first and use that instead of creating a new one.
static GuestSurface* CreateSurface(uint32_t width, uint32_t height, uint32_t format, uint32_t multiSample, GuestSurfaceCreateParams* params) 
{
    GuestSurface* surface = nullptr;
    uint32_t baseValue = params ? params->base.get() : -1;
    if (params) {
        for (auto& entry : g_surfaceCache) {
            GuestSurface* cachedSurface = entry.first;
            uint32_t cachedBase = entry.second;
            if (cachedSurface &&
                cachedSurface->width == width &&
                cachedSurface->height == height &&
                cachedSurface->guestFormat == format &&
                cachedBase == baseValue) {
                surface = cachedSurface;
                break;
            }
        }
    }
    if (!surface) {
        // printf("CreateSurface: w: %d, h: %d, f: %d, ms: %d\n", width, height, format, multiSample);
        RenderTextureDesc desc;
        desc.dimension = RenderTextureDimension::TEXTURE_2D;
        desc.width = width;
        desc.height = height;
        desc.depth = 1;
        desc.mipLevels = 1;
        desc.arraySize = 1;
        // desc.multisampling.sampleCount = multiSample != 0 && Config::AntiAliasing != EAntiAliasing::None ? int32_t(Config::AntiAliasing.Value) : RenderSampleCount::COUNT_1;
        if (multiSample == 0) {
            desc.multisampling.sampleCount = RenderSampleCount::COUNT_1;
        } else {
            desc.multisampling.sampleCount = multiSample == 1 ? RenderSampleCount::COUNT_2 : RenderSampleCount::COUNT_4;
        }
        desc.format = ConvertFormat(format);
        desc.flags = RenderFormatIsDepth(desc.format) ? RenderTextureFlag::DEPTH_TARGET : RenderTextureFlag::RENDER_TARGET;

        surface = g_userHeap.AllocPhysical<GuestSurface>(RenderFormatIsDepth(desc.format) ?
            ResourceType::DepthStencil : ResourceType::RenderTarget);

        surface->textureHolder = g_device->createTexture(desc);
        surface->texture = surface->textureHolder.get();
        surface->width = width;
        surface->height = height;
        surface->format = desc.format;
        surface->guestFormat = format;
        surface->sampleCount = desc.multisampling.sampleCount;

        RenderTextureViewDesc viewDesc;
        viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
        viewDesc.format = desc.format;
        viewDesc.mipLevels = 1;
        surface->textureView = surface->textureHolder->createTextureView(viewDesc);
        surface->descriptorIndex = g_textureDescriptorAllocator.allocate();
        g_textureDescriptorSet->setTexture(surface->descriptorIndex, surface->textureHolder.get(), RenderTextureLayout::SHADER_READ, surface->textureView.get());

    #ifdef _DEBUG 
        surface->texture->setName(fmt::format("{} {:X}", desc.flags & RenderTextureFlag::RENDER_TARGET ? "Render Target" : "Depth Stencil", g_memory.MapVirtual(surface)));
    #endif
        if (params) {
            surface->wasCached = true;
            g_surfaceCache.emplace_back(surface, baseValue);
        }
    }

    return surface;
}

static void FlushViewport()
{
    auto& commandList = g_commandLists[g_frame];

    if (g_dirtyStates.viewport)
    {
        auto viewport = g_viewport;

        // if (viewport.minDepth > viewport.maxDepth)
        //     std::swap(viewport.minDepth, viewport.maxDepth);

        commandList->setViewports(viewport);

        g_dirtyStates.viewport = false;
    }

    if (g_dirtyStates.scissorRect)
    {
        auto scissorRect = g_scissorTestEnable ? g_scissorRect : RenderRect(
            g_viewport.x,
            g_viewport.y,
            g_viewport.x + g_viewport.width,
            g_viewport.y + g_viewport.height);

        commandList->setScissors(scissorRect);

        g_dirtyStates.scissorRect = false;
    }
}

static void StretchRect(GuestDevice* device, uint32_t flags, uint32_t, GuestTexture* texture, uint32_t, uint32_t, uint32_t destSliceOrFace)
{
    // printf("StretchRect %x\n", texture);
    RenderCommand cmd;
    cmd.type = RenderCommandType::StretchRect;
    cmd.stretchRect.flags = flags;
    cmd.stretchRect.texture = texture;
    cmd.stretchRect.destSliceOrFace = destSliceOrFace;
    g_renderQueue.enqueue(cmd);
}

static void SetTextureInRenderThread(uint32_t index, GuestTexture* texture);
static void SetSurface(uint32_t index, GuestSurface* surface);

static void ProcStretchRect(const RenderCommand& cmd)
{
    const auto& args = cmd.stretchRect;

    const bool isDepthStencil = (args.flags & 0x4) != 0;
    const auto surface = isDepthStencil ? g_depthStencil : g_renderTarget;
    if (surface == nullptr)
        return;

    // Erase previous pending command so it doesn't cause the texture to be overriden.
    if (args.texture->sourceSurface != nullptr)
        args.texture->sourceSurface->destinationTextures.erase(args.texture);

    args.texture->sourceSurface = surface;
    // printf("ProcStretchRect: surface - %x %x ? (%x : %x)\n", surface, isDepthStencil, g_depthStencil, g_renderTarget);
    surface->destinationTextures.emplace(args.texture, args.destSliceOrFace);

    // If the texture is assigned to any slots, set it again. This'll also push the barrier.
    for (uint32_t i = 0; i < std::size(g_textures); i++)
    {
        if (g_textures[i] == args.texture)
        {
            // TODO: Render depth directly to slice and avoid copy
            // Set the original texture for MSAA and surface-to-array textures as they always get resolved.
            if (surface->sampleCount != RenderSampleCount::COUNT_1 ||
                args.texture->type == ResourceType::ArrayTexture)
            {
                SetTextureInRenderThread(i, args.texture);
                g_pendingResolves.emplace(surface);
            }
            else
            {
                SetSurface(i, surface);
            }
        }
    }

    // Remember to clear later.
    g_pendingSurfaceCopies.emplace(surface);
}

static void SetDefaultViewport(GuestDevice* device, GuestSurface* surface)
{
    if (surface != nullptr)
    {
        RenderCommand cmd;
        cmd.type = RenderCommandType::SetViewport;
        cmd.setViewport.x = 0.0f;
        cmd.setViewport.y = 0.0f;
        cmd.setViewport.width = float(surface->width);
        cmd.setViewport.height = float(surface->height);
        cmd.setViewport.minDepth = 0.0f;
        cmd.setViewport.maxDepth = 1.0f;
        g_renderQueue.enqueue(cmd);

        device->viewport.x = 0.0f;
        device->viewport.y = 0.0f;
        device->viewport.width = float(surface->width);
        device->viewport.height = float(surface->height);
        device->viewport.minZ = 0.0f;
        device->viewport.maxZ = 1.0f;
    }
}

static void SetRenderTarget(GuestDevice* device, uint32_t index, GuestSurface* renderTarget) 
{
    if (index == 0)
    {
        RenderCommand cmd;
        cmd.type = RenderCommandType::SetRenderTarget;
        cmd.setRenderTarget.renderTarget = renderTarget;
        g_renderQueue.enqueue(cmd);

        SetDefaultViewport(device, renderTarget);
    }
    else
    {
        // Multiple targets are not currently handled. Make sure any attempt to set them is nullptr.
        assert(renderTarget == nullptr);
    }
}

static void ProcSetRenderTarget(const RenderCommand& cmd)
{
    const auto& args = cmd.setRenderTarget;
    SetDirtyValue(g_dirtyStates.renderTargetAndDepthStencil, g_renderTarget, args.renderTarget);
    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.renderTargetFormat, args.renderTarget != nullptr ? args.renderTarget->format : RenderFormat::UNKNOWN);
    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.sampleCount, args.renderTarget != nullptr ? args.renderTarget->sampleCount : RenderSampleCount::COUNT_1);

    // When alpha to coverage is enabled, update the alpha test mode as it's dependent on sample count.
    SetAlphaTestMode((g_pipelineState.specConstants & (SPEC_CONSTANT_ALPHA_TEST | SPEC_CONSTANT_ALPHA_TO_COVERAGE)) != 0);
}

static void SetDepthStencilSurface(GuestDevice* device, GuestSurface* depthStencil) 
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::SetDepthStencilSurface;
    cmd.setDepthStencilSurface.depthStencil = depthStencil;
    g_renderQueue.enqueue(cmd);

    SetDefaultViewport(device, depthStencil);
}

static void ProcSetDepthStencilSurface(const RenderCommand& cmd)
{
    const auto& args = cmd.setDepthStencilSurface;

    SetDirtyValue(g_dirtyStates.renderTargetAndDepthStencil, g_depthStencil, args.depthStencil);
    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.depthStencilFormat, args.depthStencil != nullptr ? args.depthStencil->format : RenderFormat::UNKNOWN);
}

static bool PopulateBarriersForStretchRect(GuestSurface* renderTarget, GuestSurface* depthStencil)
{
    bool addedAny = false;

    for (const auto surface : { renderTarget, depthStencil })
    {
        if (surface != nullptr && !surface->destinationTextures.empty())
        {
            const bool multiSampling = surface->sampleCount != RenderSampleCount::COUNT_1;

            RenderTextureLayout srcLayout;
            RenderTextureLayout dstLayout;
            bool shaderResolve = true;

            if (multiSampling)
            {
                if (!RenderFormatIsDepth(surface->format) || g_capabilities.resolveModes)
                {
                    srcLayout = RenderTextureLayout::RESOLVE_SOURCE;
                    dstLayout = RenderTextureLayout::RESOLVE_DEST;
                    shaderResolve = false;
                }
            }

            if (shaderResolve)
            {
                srcLayout = RenderTextureLayout::SHADER_READ;
                dstLayout = (RenderFormatIsDepth(surface->format) ? RenderTextureLayout::DEPTH_WRITE : RenderTextureLayout::COLOR_WRITE);
            }

            AddBarrier(surface, srcLayout);

            for (const auto [texture, _] : surface->destinationTextures)
                AddBarrier(texture, dstLayout);

            addedAny = true;
        }
    }

    return addedAny;
}

static void ExecutePendingStretchRectCommands(GuestSurface* renderTarget, GuestSurface* depthStencil, const RenderRect* scissor = nullptr)
{
    auto& commandList = g_commandLists[g_frame];

    for (const auto surface : { renderTarget, depthStencil })
    {
        if (surface != nullptr && !surface->destinationTextures.empty())
        {
            const bool multiSampling = surface->sampleCount != RenderSampleCount::COUNT_1;
            const bool isDepthStencil = RenderFormatIsDepth(surface->format);

            for (const auto [texture, slice] : surface->destinationTextures)
            {
                bool shaderResolve = true;

                if (multiSampling)
                {
                    if (!isDepthStencil || g_capabilities.resolveModes)
                    {
                        if (isDepthStencil)
                            commandList->resolveTextureRegion(texture->texture, 0, 0, surface->texture, nullptr, RenderResolveMode::MIN);
                        else
                            commandList->resolveTexture(texture->texture, surface->texture);

                        shaderResolve = false;
                    }
                }

                if (shaderResolve)
                {
                    RenderPipeline* pipeline = nullptr;

                    if (multiSampling)
                    {
                        uint32_t pipelineIndex = 0;

                        switch (surface->sampleCount)
                        {
                        case RenderSampleCount::COUNT_2:
                            pipelineIndex = 0;
                            break;
                        case RenderSampleCount::COUNT_4:
                            pipelineIndex = 1;
                            break;
                        case RenderSampleCount::COUNT_8:
                            pipelineIndex = 2;
                            break;
                        default:
                            assert(false && "Unsupported MSAA sample count");
                            break;
                        }

                        if (isDepthStencil)
                        {
                            pipeline = g_resolveMsaaDepthPipelines[pipelineIndex].get();
                        }
                        else
                        {
                            auto& resolveMsaaColorPipeline = g_resolveMsaaColorPipelines[surface->format][pipelineIndex];
                            if (resolveMsaaColorPipeline == nullptr)
                            {
                                RenderGraphicsPipelineDesc desc;
                                desc.pipelineLayout = g_pipelineLayout.get();
                                desc.vertexShader = g_copyShader.get();
                                desc.pixelShader = g_resolveMsaaColorShaders[pipelineIndex].get();
                                desc.renderTargetFormat[0] = texture->format;
                                desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
                                desc.renderTargetCount = 1;
                                resolveMsaaColorPipeline = g_device->createGraphicsPipeline(desc);
                            }

                            pipeline = resolveMsaaColorPipeline.get();
                        }
                    }
                    else
                    {
                        if (isDepthStencil)
                        {
                            pipeline = g_copyDepthPipeline.get();
                        }
                        else
                        {
                            auto& copyColorPipeline = g_copyColorPipelines[texture->format];
                            if (copyColorPipeline == nullptr)
                            {
                                RenderGraphicsPipelineDesc desc;
                                desc.pipelineLayout = g_pipelineLayout.get();
                                desc.vertexShader = g_copyShader.get();
                                desc.pixelShader = g_copyColorShader.get();
                                desc.renderTargetFormat[0] = texture->format;
                                desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
                                desc.renderTargetCount = 1;
                                copyColorPipeline = g_device->createGraphicsPipeline(desc);
                            }

                            pipeline = copyColorPipeline.get();
                        }
                    }

                    auto& framebuffer = texture->framebuffers[slice];
                    if (framebuffer == nullptr)
                    {
                        if (isDepthStencil)
                        {
                            RenderTextureViewDesc viewDesc;
                            viewDesc.format = texture->format;
                            viewDesc.dimension = texture->viewDimension;
                            viewDesc.mipLevels = texture->mipLevels;
                            viewDesc.arrayIndex = slice;
                            viewDesc.arraySize = 1;
                            auto& view = texture->framebufferViews.emplace_back(texture->texture->createTextureView(viewDesc));

                            RenderFramebufferDesc desc;
                            desc.depthAttachmentView = view.get();
                            framebuffer = g_device->createFramebuffer(desc);
                        }
                        else
                        {
                            RenderFramebufferDesc desc;
                            desc.colorAttachments = const_cast<const RenderTexture**>(&texture->texture);
                            desc.colorAttachmentsCount = 1;
                            framebuffer = g_device->createFramebuffer(desc);
                        }
                    }

                    if (g_framebuffer != framebuffer.get())
                    {
                        commandList->setFramebuffer(framebuffer.get());
                        g_framebuffer = framebuffer.get();
                    }

                    commandList->setPipeline(pipeline);
                    commandList->setViewports(RenderViewport(0.0f, 0.0f, float(texture->width), float(texture->height), 0.0f, 1.0f));
                    commandList->setScissors(scissor != nullptr ? *scissor : RenderRect(0, 0, texture->width, texture->height));
                    commandList->setGraphicsPushConstants(0, &surface->descriptorIndex, 0, sizeof(uint32_t));
                    commandList->drawInstanced(6, 1, 0, 0);

                    g_dirtyStates.renderTargetAndDepthStencil = true;
                    g_dirtyStates.viewport = true;
                    g_dirtyStates.pipelineState = true;
                    g_dirtyStates.scissorRect = true;

                    if (g_backend != Backend::D3D12)
                    {
                        g_dirtyStates.vertexShaderConstants = true; // The push constant call invalidates vertex shader constants.
                        g_dirtyStates.depthBias = true; // Static depth bias in copy pipeline invalidates dynamic depth bias.
                    }
                }

                texture->sourceSurface = nullptr;

                // Check if any texture slots had this texture assigned, and make it point back at the original texture.
                for (uint32_t i = 0; i < std::size(g_textures); i++)
                {
                    if (g_textures[i] == texture)
                        SetTextureInRenderThread(i, texture);
                }
            }

            surface->destinationTextures.clear();
        }
    }
}

static void ProcExecutePendingStretchRectCommands(const RenderCommand& cmd)
{
    bool foundAny = false;

    for (const auto surface : g_pendingSurfaceCopies)
    {
        // Depth stencil textures in this game are guaranteed to be transient.
        if (!RenderFormatIsDepth(surface->format))
            foundAny |= PopulateBarriersForStretchRect(surface, nullptr);
    }

    if (foundAny)
    {
        FlushBarriers();

        for (const auto surface : g_pendingSurfaceCopies)
        {
            if (!RenderFormatIsDepth(surface->format))
                ExecutePendingStretchRectCommands(surface, nullptr);

            for (const auto [texture, _] : surface->destinationTextures)
                texture->sourceSurface = nullptr;

            surface->destinationTextures.clear();
        }
    }

    g_pendingSurfaceCopies.clear();
    g_pendingResolves.clear();
}

static void SetFramebufferImpl(GuestSurface* renderTarget, GuestSurface* depthStencil, bool settingForClear);

static void ProfileDraw(const char* vs, const char* ps, uint32_t count)
{
    static const bool s_draws = Debug::Get("GPU_PROFILE_DRAWS") != nullptr;
    if (!(s_draws || g_liveProfileDraws) || g_profilePool == nullptr || g_renderFrameIndex != ProfileFrame() || g_profileLabels.size() >= kProfileQueries - 1)
        return;
    g_profileDraws.push_back({ uint32_t(g_profileLabels.size()), vs, ps, count });
    g_commandLists[g_frame]->writeTimestamp(g_profilePool.get(), uint32_t(g_profileLabels.size()));
    g_profileLabels.push_back("draw");
}

static void SetFramebuffer(GuestSurface* renderTarget, GuestSurface* depthStencil, bool settingForClear)
{
    const auto* before = g_framebuffer;
    SetFramebufferImpl(renderTarget, depthStencil, settingForClear);
    if (g_framebuffer != before)
    {
        ++g_renderCounters.framebufferChanges;
        if (g_profilePool != nullptr && g_renderFrameIndex == ProfileFrame() && g_profileLabels.size() < kProfileQueries - 1)
        {
            g_commandLists[g_frame]->writeTimestamp(g_profilePool.get(), uint32_t(g_profileLabels.size()));
            g_profileLabels.push_back(fmt::format("color {}x{} fmt {} depth {}x{} mrt {} clear {} (draws before: {})",
                renderTarget ? renderTarget->width : 0, renderTarget ? renderTarget->height : 0, renderTarget ? uint32_t(renderTarget->format) : 0,
                depthStencil ? depthStencil->width : 0, depthStencil ? depthStencil->height : 0, g_extraRenderTargets[0] != nullptr,
                settingForClear, g_renderCounters.flushes));
        }
        // RELIBERTY_LOG_FB_FRAME=<n>: log every framebuffer change of render frame n.
        static const uint32_t s_logFrame = [] { const char* v = Debug::Get("LOG_FB_FRAME"); return v ? uint32_t(strtoul(v, nullptr, 10)) : ~0u; }();
        if (g_renderFrameIndex == s_logFrame)
            LOGF_IMPL(Utility, "Video", "fb change {}: color {}x{} fmt {} depth {}x{} extra {} {} {} clear {} draws so far {}", g_renderCounters.framebufferChanges,
                renderTarget ? renderTarget->width : 0, renderTarget ? renderTarget->height : 0, renderTarget ? uint32_t(renderTarget->format) : 0,
                depthStencil ? depthStencil->width : 0, depthStencil ? depthStencil->height : 0,
                g_extraRenderTargets[0] != nullptr, g_extraRenderTargets[1] != nullptr, g_extraRenderTargets[2] != nullptr, settingForClear,
                g_renderCounters.flushes);
    }
}

static void SetFramebufferImpl(GuestSurface* renderTarget, GuestSurface* depthStencil, bool settingForClear)
{
    if (settingForClear || g_dirtyStates.renderTargetAndDepthStencil)
    {
        // printf("SetFramebuffer %x %x\n", renderTarget, depthStencil);
        GuestSurface* framebufferContainer = nullptr;
        RenderTexture* framebufferKey = nullptr;

        if (renderTarget != nullptr && depthStencil != nullptr)
        {
            framebufferContainer = depthStencil; // Backbuffer texture changes per frame so we can't use the depth stencil as the key.
            framebufferKey = renderTarget->texture;
        }
        else if (renderTarget != nullptr && depthStencil == nullptr)
        {
            framebufferContainer = renderTarget;
            framebufferKey = renderTarget->texture; // Backbuffer texture changes per frame so we can't assume nullptr for it.
        }
        else if (renderTarget == nullptr && depthStencil != nullptr)
        {
            framebufferContainer = depthStencil;
            framebufferKey = nullptr;
        }

        auto& commandList = g_commandLists[g_frame];

        if (renderTarget != nullptr && g_extraRenderTargets[0] != nullptr)
        {
            // Multiple render targets: framebuffers cached by their attachments (g_mrtFramebuffers).
            const RenderTexture* attachments[4] = { renderTarget->texture };
            uint32_t count = 1;
            while (count < 4 && g_extraRenderTargets[count - 1] != nullptr)
            {
                attachments[count] = g_extraRenderTargets[count - 1]->texture;
                ++count;
            }
            const RenderTexture* keyData[5] = { attachments[0], attachments[1], attachments[2], attachments[3],
                depthStencil != nullptr ? depthStencil->texture : nullptr };
            auto& framebuffer = g_mrtFramebuffers[XXH3_64bits(keyData, sizeof(keyData))];
            if (framebuffer == nullptr)
            {
                RenderFramebufferDesc desc;
                desc.colorAttachments = attachments;
                desc.colorAttachmentsCount = count;
                if (depthStencil != nullptr)
                    desc.depthAttachment = depthStencil->texture;
                framebuffer = g_device->createFramebuffer(desc);
            }
            if (g_framebuffer != framebuffer.get())
            {
                commandList->setFramebuffer(framebuffer.get());
                g_framebuffer = framebuffer.get();
            }
        }
        else if (framebufferContainer != nullptr)
        {
            auto& framebuffer = framebufferContainer->framebuffers[framebufferKey];

            if (framebuffer == nullptr)
            {
                RenderFramebufferDesc desc;

                if (renderTarget != nullptr)
                {
                    desc.colorAttachments = const_cast<const RenderTexture**>(&renderTarget->texture);
                    desc.colorAttachmentsCount = 1;
                }

                if (depthStencil != nullptr)
                    desc.depthAttachment = depthStencil->texture;

                framebuffer = g_device->createFramebuffer(desc);
            }

            if (g_framebuffer != framebuffer.get())
            {
                commandList->setFramebuffer(framebuffer.get());
                g_framebuffer = framebuffer.get();
            }
        }
        else if (g_framebuffer != nullptr)
        {
            commandList->setFramebuffer(nullptr);
            g_framebuffer = nullptr;
        }

        if (g_halfPixelOffsetOverride)
        {
            SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.halfPixelOffsetX, g_halfPixelOffsetOverrideX);
            SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.halfPixelOffsetY, g_halfPixelOffsetOverrideY);
        }
        else if (g_framebuffer != nullptr)
        {
            SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.halfPixelOffsetX, 1.0f / float(g_framebuffer->getWidth()));
            SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.halfPixelOffsetY, -1.0f / float(g_framebuffer->getHeight()));
        }

        g_dirtyStates.renderTargetAndDepthStencil = settingForClear;
    }
}

static void Clear(GuestDevice* device, uint32_t flags, uint32_t, be<float>* color, double z, uint32_t stencil)
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::Clear;
    cmd.clear.flags = flags;
    cmd.clear.color[0] = color[0];
    cmd.clear.color[1] = color[1];
    cmd.clear.color[2] = color[2];
    cmd.clear.color[3] = color[3];
    cmd.clear.z = float(z);
    cmd.clear.stencil = stencil;
    g_renderQueue.enqueue(cmd);
}

static void ProcClear(const RenderCommand& cmd)
{
    const auto& args = cmd.clear;

    if (PopulateBarriersForStretchRect(g_renderTarget, g_depthStencil))
    {
        FlushBarriers();
        ExecutePendingStretchRectCommands(g_renderTarget, g_depthStencil);
    }

    AddBarrier(g_renderTarget, RenderTextureLayout::COLOR_WRITE);
    AddBarrier(g_depthStencil, RenderTextureLayout::DEPTH_WRITE);
    FlushBarriers();

    bool canClearInOnePass = (g_renderTarget == nullptr) || (g_depthStencil == nullptr) ||
        (g_renderTarget->width == g_depthStencil->width && g_renderTarget->height == g_depthStencil->height);

    if (canClearInOnePass)
    {
        SetFramebuffer(g_renderTarget, g_depthStencil, true);
    }

    auto& commandList = g_commandLists[g_frame];

    if (g_renderTarget != nullptr && (args.flags & D3DCLEAR_TARGET) != 0)
    {
        if (!canClearInOnePass) {
            SetFramebuffer(g_renderTarget, nullptr, true);
        }

        commandList->clearColor(0, RenderColor(args.color[0], args.color[1], args.color[2], args.color[3]));
    }

    const bool clearDepth = (args.flags & D3DCLEAR_ZBUFFER) != 0;
    const bool clearStencil = (args.flags & D3DCLEAR_STENCIL) != 0;
    if (g_depthStencil != nullptr && (clearDepth || clearStencil))
    {
        if (!canClearInOnePass) {
            SetFramebuffer(nullptr, g_depthStencil, true);
        }

        commandList->clearDepthStencil(clearDepth, clearStencil, args.z, args.stencil);
    }
}

static void SetViewport(GuestDevice* device, GuestViewport* viewport)
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::SetViewport;
    cmd.setViewport.x = viewport->x;
    cmd.setViewport.y = viewport->y;
    cmd.setViewport.width = viewport->width;
    cmd.setViewport.height = viewport->height;
    cmd.setViewport.minDepth = viewport->minZ;
    cmd.setViewport.maxDepth = viewport->maxZ;
    g_renderQueue.enqueue(cmd);

    device->viewport.x = float(viewport->x);
    device->viewport.y = float(viewport->y);
    device->viewport.width = float(viewport->width);
    device->viewport.height = float(viewport->height);
    device->viewport.minZ = viewport->minZ;
    device->viewport.maxZ = viewport->maxZ;
}

static void ProcSetViewport(const RenderCommand& cmd)
{
    const auto& args = cmd.setViewport;

    SetDirtyValue<float>(g_dirtyStates.viewport, g_viewport.x, args.x);
    SetDirtyValue<float>(g_dirtyStates.viewport, g_viewport.y, args.y);
    SetDirtyValue<float>(g_dirtyStates.viewport, g_viewport.width, args.width);
    SetDirtyValue<float>(g_dirtyStates.viewport, g_viewport.height, args.height);
    SetDirtyValue<float>(g_dirtyStates.viewport, g_viewport.minDepth, args.minDepth);
    SetDirtyValue<float>(g_dirtyStates.viewport, g_viewport.maxDepth, args.maxDepth);
    
    uint32_t specConstants = g_pipelineState.specConstants;
    if (args.minDepth > args.maxDepth)
        specConstants |= SPEC_CONSTANT_REVERSE_Z;
    else 
        specConstants &= ~SPEC_CONSTANT_REVERSE_Z;

    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.specConstants, specConstants);

    g_dirtyStates.scissorRect |= g_dirtyStates.viewport;
}

static void SetTexture(GuestDevice* device, uint32_t index, GuestTexture* texture) 
{
    // printf("SetTexture: %x %d %x\n", device, index, texture);

    RenderCommand cmd;
    cmd.type = RenderCommandType::SetTexture;
    cmd.setTexture.index = index;
    cmd.setTexture.texture = texture;
    g_renderQueue.enqueue(cmd);
}

static void SetTextureInRenderThread(uint32_t index, GuestTexture* texture)
{
    AddBarrier(texture, RenderTextureLayout::SHADER_READ);

    auto viewDimension = texture != nullptr ? texture->viewDimension : RenderTextureViewDimension::UNKNOWN;

    SetDirtyValue(g_dirtyStates.sharedConstants, SharedTexture2DIndex(index),
        viewDimension == RenderTextureViewDimension::TEXTURE_2D ? texture->descriptorIndex : TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D);

    SetDirtyValue(g_dirtyStates.sharedConstants, SharedTexture2DArrayIndex(index), texture != nullptr &&
        viewDimension == RenderTextureViewDimension::TEXTURE_2D ? texture->descriptorIndex : TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D_ARRAY);

    SetDirtyValue(g_dirtyStates.sharedConstants, SharedTextureCubeIndex(index), texture != nullptr &&
        viewDimension == RenderTextureViewDimension::TEXTURE_CUBE ? texture->descriptorIndex : TEXTURE_DESCRIPTOR_NULL_TEXTURE_CUBE);
}

static void SetSurface(uint32_t index, GuestSurface* surface)
{
    AddBarrier(surface, RenderTextureLayout::SHADER_READ);

    SetDirtyValue(g_dirtyStates.sharedConstants, SharedTexture2DIndex(index), surface->descriptorIndex);
    SetDirtyValue(g_dirtyStates.sharedConstants, SharedTexture2DArrayIndex(index), uint32_t(TEXTURE_DESCRIPTOR_NULL_TEXTURE_2D_ARRAY));
    SetDirtyValue(g_dirtyStates.sharedConstants, SharedTextureCubeIndex(index), uint32_t(TEXTURE_DESCRIPTOR_NULL_TEXTURE_CUBE));
}

static void ProcSetTexture(const RenderCommand& cmd)
{
    const auto& args = cmd.setTexture;

    // If a pending copy operation is detected, set the source surface. The indices will be fixed later if flushing is necessary.
    bool shouldSetTexture = true;
    if (args.texture != nullptr && args.texture->sourceSurface != nullptr)
    {
        // TODO: Render depth directly to slice and avoid copy
        // MSAA surfaces or surface-to-array need to be resolved and cannot be used directly.
        if (args.texture->sourceSurface->sampleCount != RenderSampleCount::COUNT_1 ||
            args.texture->type == ResourceType::ArrayTexture)
        {
            g_pendingResolves.emplace(args.texture->sourceSurface);
        }
        else
        {
            SetSurface(args.index, args.texture->sourceSurface);
            shouldSetTexture = false;
        }
    }
    
    if (shouldSetTexture)
        SetTextureInRenderThread(args.index, args.texture);

    if (args.index < std::size(g_sharedConstants.fetchScale))
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.fetchScale[args.index], args.texture != nullptr ? args.texture->scale : 1.0f);

    g_textures[args.index] = args.texture;
}

static void SetScissorRect(GuestDevice* device, GuestRect* rect)
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::SetScissorRect;
    cmd.setScissorRect.top = rect->top;
    cmd.setScissorRect.left = rect->left;
    cmd.setScissorRect.bottom = rect->bottom;
    cmd.setScissorRect.right = rect->right;
    g_renderQueue.enqueue(cmd);
}

static void ProcSetScissorRect(const RenderCommand& cmd)
{
    const auto& args = cmd.setScissorRect;

    SetDirtyValue<int32_t>(g_dirtyStates.scissorRect, g_scissorRect.top, args.top);
    SetDirtyValue<int32_t>(g_dirtyStates.scissorRect, g_scissorRect.left, args.left);
    SetDirtyValue<int32_t>(g_dirtyStates.scissorRect, g_scissorRect.bottom, args.bottom);
    SetDirtyValue<int32_t>(g_dirtyStates.scissorRect, g_scissorRect.right, args.right);
}

static RenderShader* GetOrLinkShader(GuestShader* guestShader, uint32_t specConstants)
{
    if (g_backend != Backend::D3D12 ||
        guestShader->shaderCacheEntry == nullptr || 
        guestShader->shaderCacheEntry->specConstantsMask == 0)
    {
        std::lock_guard lock(guestShader->mutex);

        if (guestShader->shader == nullptr)
        {
            assert(guestShader->shaderCacheEntry != nullptr);

            switch (g_backend) {
            case Backend::VULKAN:
            {
                auto compressedSpirvData = g_shaderCache.get() + guestShader->shaderCacheEntry->spirvOffset;

                std::vector<uint8_t> decoded(smolv::GetDecodedBufferSize(compressedSpirvData, guestShader->shaderCacheEntry->spirvSize));
                bool result = smolv::Decode(compressedSpirvData, guestShader->shaderCacheEntry->spirvSize, decoded.data(), decoded.size());
                assert(result);

                // RELIBERTY_XENOS_SHADER_OVERRIDE_DIR=<dir>: a game shader whose <dir>/<name>.spv exists
                // (shaders/deferred_lighting/23.xsh -> deferred_lighting_23.spv, compiled with
                // tools/shader_override.sh) is replaced by it, e.g. an instrumented copy that outputs
                // an intermediate register.
                static const char* s_overrideDir = Debug::Get("XENOS_SHADER_OVERRIDE_DIR");
                if (s_overrideDir != nullptr)
                {
                    std::string name = guestShader->shaderCacheEntry->filename;
                    if (name.rfind("shaders/", 0) == 0)
                        name = name.substr(8);
                    if (auto dot = name.rfind(".xsh"); dot != std::string::npos)
                        name.resize(dot);
                    for (char& c : name)
                        if (c == '/')
                            c = '_';
                    const std::filesystem::path path = std::filesystem::path(s_overrideDir) / (name + ".spv");
                    std::ifstream in(path, std::ios::binary);
                    if (in)
                    {
                        decoded.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                        LOGF_IMPL(Utility, "Xenos", "shader override: {} from {} ({} bytes)", guestShader->shaderCacheEntry->filename, path.string(), decoded.size());
                    }
                }

                guestShader->shader = g_device->createShader(decoded.data(), decoded.size(), "shaderMain", RenderShaderFormat::SPIRV);
                break;
            }
            case Backend::D3D12:
            {
                guestShader->shader = g_device->createShader(g_shaderCache.get() + guestShader->shaderCacheEntry->dxilOffset, 
                    guestShader->shaderCacheEntry->dxilSize, "shaderMain", RenderShaderFormat::DXIL);
                break;
            }
            case Backend::METAL:
            {
                guestShader->shader = g_device->createShader(g_shaderCache.get() + guestShader->shaderCacheEntry->airOffset,
                    guestShader->shaderCacheEntry->airSize, "shaderMain", RenderShaderFormat::METAL);
                break;
            }
            }

#ifdef _DEBUG
            guestShader->shader->setName(fmt::format("{}:{:x}", guestShader->shaderCacheEntry->filename, guestShader->shaderCacheEntry->hash));
#endif
        }

        return guestShader->shader.get();
    }

    specConstants &= guestShader->shaderCacheEntry->specConstantsMask;

    RenderShader* shader;
    {
        std::lock_guard lock(guestShader->mutex);
        shader = guestShader->linkedShaders[specConstants].get();
    }


    return shader;
}

static void SanitizePipelineState(PipelineState& pipelineState)
{
    if (!pipelineState.zEnable && !pipelineState.stencilEnable)
    {
        pipelineState.depthStencilFormat = RenderFormat::UNKNOWN;
    }

    if (!pipelineState.zEnable)
    {
        pipelineState.zWriteEnable = false;
        pipelineState.zFunc = RenderComparisonFunction::LESS;
        pipelineState.slopeScaledDepthBias = 0.0f;
        pipelineState.depthBias = 0;
    }

    if (!pipelineState.stencilEnable)
    {
        pipelineState.stencilTwoSided = false;
        pipelineState.stencilFunc = RenderComparisonFunction::ALWAYS;
        pipelineState.stencilFail = RenderStencilOp::KEEP;
        pipelineState.stencilZFail = RenderStencilOp::KEEP;
        pipelineState.stencilPass = RenderStencilOp::KEEP;
        pipelineState.stencilMask = 0xFFFFFFFF;
        pipelineState.stencilWriteMask = 0xFFFFFFFF;
        pipelineState.stencilRef = 0;
    }
    if (!pipelineState.stencilEnable || pipelineState.cullMode == RenderCullMode::BACK)
    {
        pipelineState.stencilMaskBack = pipelineState.stencilMask;
        pipelineState.stencilWriteMaskBack = pipelineState.stencilWriteMask;
        pipelineState.stencilRefBack = pipelineState.stencilRef;
    }
    else if (pipelineState.cullMode == RenderCullMode::FRONT)
    {
        pipelineState.stencilMask = pipelineState.stencilMaskBack;
        pipelineState.stencilWriteMask = pipelineState.stencilWriteMaskBack;
        pipelineState.stencilRef = pipelineState.stencilRefBack;
    }

    if (!pipelineState.stencilTwoSided)
    {
        pipelineState.stencilFuncCCW = pipelineState.stencilFunc;
        pipelineState.stencilFailCCW = pipelineState.stencilFail;
        pipelineState.stencilZFailCCW = pipelineState.stencilZFail;
        pipelineState.stencilPassCCW = pipelineState.stencilPass;
    }

    if (pipelineState.slopeScaledDepthBias == 0.0f)
        pipelineState.slopeScaledDepthBias = 0.0f; // Remove sign.

    // RT0 stays in the pipeline (with a zero write mask) while an extra target writes: MRT
    // attachments follow it, and passes like GTA IV's AA edge pass write only RT2.
    const bool extraTargetWrites = pipelineState.extraColorWriteEnable[0] != 0 || pipelineState.extraColorWriteEnable[1] != 0 ||
        pipelineState.extraColorWriteEnable[2] != 0;
    if (!pipelineState.colorWriteEnable)
    {
        pipelineState.alphaBlendEnable = false;
        if (!extraTargetWrites)
            pipelineState.renderTargetFormat = RenderFormat::UNKNOWN;
    }

    if (!pipelineState.alphaBlendEnable)
    {
        pipelineState.srcBlend = RenderBlend::ONE;
        pipelineState.destBlend = RenderBlend::ZERO;
        pipelineState.blendOp = RenderBlendOperation::ADD;
        pipelineState.srcBlendAlpha = RenderBlend::ONE;
        pipelineState.destBlendAlpha = RenderBlend::ZERO;
        pipelineState.blendOpAlpha = RenderBlendOperation::ADD;
    }

    for (size_t i = 0; i < 16; i++)
    {
        if (!pipelineState.vertexDeclaration->vertexStreams[i])
            pipelineState.vertexStrides[i] = 0;
    }

    uint32_t specConstantsMask = 0;
    if (pipelineState.vertexShader->shaderCacheEntry != nullptr)
        specConstantsMask |= pipelineState.vertexShader->shaderCacheEntry->specConstantsMask;

    if (pipelineState.pixelShader != nullptr && pipelineState.pixelShader->shaderCacheEntry != nullptr)
        specConstantsMask |= pipelineState.pixelShader->shaderCacheEntry->specConstantsMask;

    pipelineState.specConstants &= specConstantsMask;

    // These are dynamic on a fast-linked pipeline, so they must not split the hash. Depth and
    // stencil formats were already chosen from the real enables above.
    if (g_useShaderLibraries)
    {
        pipelineState.cullMode = RenderCullMode::NONE;
        pipelineState.frontFace = RenderFrontFace::CLOCKWISE;
        pipelineState.zEnable = false;
        pipelineState.zWriteEnable = false;
        pipelineState.zFunc = RenderComparisonFunction::LESS;
        pipelineState.stencilEnable = false;
        pipelineState.stencilTwoSided = false;
        pipelineState.stencilFunc = RenderComparisonFunction::ALWAYS;
        pipelineState.stencilFail = RenderStencilOp::KEEP;
        pipelineState.stencilZFail = RenderStencilOp::KEEP;
        pipelineState.stencilPass = RenderStencilOp::KEEP;
        pipelineState.stencilFuncCCW = RenderComparisonFunction::ALWAYS;
        pipelineState.stencilFailCCW = RenderStencilOp::KEEP;
        pipelineState.stencilZFailCCW = RenderStencilOp::KEEP;
        pipelineState.stencilPassCCW = RenderStencilOp::KEEP;
        pipelineState.stencilMask = 0xFFFFFFFF;
        pipelineState.stencilWriteMask = 0xFFFFFFFF;
        pipelineState.stencilRef = 0;
        pipelineState.stencilMaskBack = 0xFFFFFFFF;
        pipelineState.stencilWriteMaskBack = 0xFFFFFFFF;
        pipelineState.stencilRefBack = 0;
    }
}

namespace XenosBridge { static void DecodeBlendControl(uint32_t blend, RenderBlendDesc& desc); }

static uint32_t SpecConstantBits(const GuestShader* shader);
static std::unique_ptr<RenderPipeline> LinkShaderLibraries(const RenderGraphicsPipelineDesc& desc, uint32_t vsSpecBits, uint32_t psSpecBits);

static std::unique_ptr<RenderPipeline> CreateGraphicsPipeline(const PipelineState& pipelineState)
{
#ifdef ASYNC_PSO_DEBUG
    ++g_pipelinesCurrentlyCompiling;
#endif

    RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = g_pipelineLayout.get();
    desc.vertexShader = GetOrLinkShader(pipelineState.vertexShader, pipelineState.specConstants);
    desc.pixelShader = pipelineState.pixelShader != nullptr ? GetOrLinkShader(pipelineState.pixelShader, pipelineState.specConstants) : nullptr;
    desc.depthFunction = pipelineState.zFunc;
    desc.depthEnabled = pipelineState.zEnable;
    desc.depthWriteEnabled = pipelineState.zWriteEnable;
    desc.depthBias = pipelineState.depthBias;
    desc.stencilEnabled = pipelineState.stencilEnable;
    desc.stencilReadMask = pipelineState.stencilMask;
    desc.stencilWriteMask = pipelineState.stencilWriteMask;
    desc.stencilReference = pipelineState.stencilRef;
    desc.stencilSeparateBackMasks = pipelineState.stencilMaskBack != pipelineState.stencilMask ||
        pipelineState.stencilWriteMaskBack != pipelineState.stencilWriteMask || pipelineState.stencilRefBack != pipelineState.stencilRef;
    desc.stencilBackReadMask = pipelineState.stencilMaskBack;
    desc.stencilBackWriteMask = pipelineState.stencilWriteMaskBack;
    desc.stencilBackReference = pipelineState.stencilRefBack;
    desc.stencilFrontFace.compareFunction = pipelineState.stencilFunc;
    desc.stencilFrontFace.failOp = pipelineState.stencilFail;
    desc.stencilFrontFace.depthFailOp = pipelineState.stencilZFail;
    desc.stencilFrontFace.passOp = pipelineState.stencilPass;
    if (pipelineState.stencilTwoSided) {
        desc.stencilBackFace.compareFunction = pipelineState.stencilFuncCCW;
        desc.stencilBackFace.failOp = pipelineState.stencilFailCCW;
        desc.stencilBackFace.depthFailOp = pipelineState.stencilZFailCCW;
        desc.stencilBackFace.passOp = pipelineState.stencilPassCCW;
    } else {
        desc.stencilBackFace = desc.stencilFrontFace;
    }
    desc.slopeScaledDepthBias = pipelineState.slopeScaledDepthBias;
    desc.dynamicDepthBiasEnabled = g_capabilities.dynamicDepthBias;
    desc.depthClipEnabled = !pipelineState.depthClamp;
    desc.primitiveTopology = pipelineState.primitiveTopology;
    desc.cullMode = pipelineState.cullMode;
    desc.frontFace = pipelineState.frontFace;
    desc.renderTargetFormat[0] = pipelineState.renderTargetFormat;
    desc.renderTargetBlend[0].blendEnabled = pipelineState.alphaBlendEnable;
    desc.renderTargetBlend[0].srcBlend = pipelineState.srcBlend;
    desc.renderTargetBlend[0].dstBlend = pipelineState.destBlend;
    desc.renderTargetBlend[0].blendOp = pipelineState.blendOp;
    desc.renderTargetBlend[0].srcBlendAlpha = pipelineState.srcBlendAlpha;
    desc.renderTargetBlend[0].dstBlendAlpha = pipelineState.destBlendAlpha;
    desc.renderTargetBlend[0].blendOpAlpha = pipelineState.blendOpAlpha;
    desc.renderTargetBlend[0].renderTargetWriteMask = pipelineState.colorWriteEnable;
    desc.renderTargetCount = pipelineState.renderTargetFormat != RenderFormat::UNKNOWN ? 1 : 0;
    for (uint32_t i = 0; i < 3 && desc.renderTargetCount == i + 1; i++)
    {
        if (pipelineState.extraRenderTargetFormats[i] == RenderFormat::UNKNOWN)
            break;
        desc.renderTargetFormat[i + 1] = pipelineState.extraRenderTargetFormats[i];
        desc.renderTargetBlend[i + 1] = desc.renderTargetBlend[0];
        if (pipelineState.extraBlendControl[i] != 0)
            XenosBridge::DecodeBlendControl(pipelineState.extraBlendControl[i], desc.renderTargetBlend[i + 1]);
        desc.renderTargetBlend[i + 1].renderTargetWriteMask = pipelineState.extraColorWriteEnable[i];
        desc.renderTargetCount = i + 2;
    }
    desc.depthTargetFormat = pipelineState.depthStencilFormat;
    desc.multisampling.sampleCount = pipelineState.sampleCount;
    desc.alphaToCoverageEnabled = pipelineState.enableAlphaToCoverage;
    desc.inputElements = pipelineState.vertexDeclaration->inputElements.get();
    desc.inputElementsCount = pipelineState.vertexDeclaration->inputElementCount;
    
    RenderSpecConstant specConstant{};
    specConstant.value = pipelineState.specConstants;
    
    if (pipelineState.specConstants != 0)
    {
        desc.specConstants = &specConstant;
        desc.specConstantsCount = 1;
    }
    
    RenderInputSlot inputSlots[16]{};
    uint32_t inputSlotIndices[16]{};
    uint32_t inputSlotCount = 0;
    
    for (size_t i = 0; i < pipelineState.vertexDeclaration->inputElementCount; i++)
    {
        auto& inputElement = pipelineState.vertexDeclaration->inputElements[i];
        auto& inputSlotIndex = inputSlotIndices[inputElement.slotIndex];
    
        if (inputSlotIndex == NULL)
            inputSlotIndex = ++inputSlotCount;
    
        auto& inputSlot = inputSlots[inputSlotIndex - 1];
        inputSlot.index = inputElement.slotIndex;
        inputSlot.stride = pipelineState.vertexStrides[inputElement.slotIndex];
        inputSlot.classification = RenderInputSlotClassification::PER_VERTEX_DATA;
    }
    
    desc.inputSlots = inputSlots;
    desc.inputSlotsCount = inputSlotCount;

    std::unique_ptr<RenderPipeline> pipeline;
    if (g_useShaderLibraries)
        pipeline = LinkShaderLibraries(desc, SpecConstantBits(pipelineState.vertexShader), SpecConstantBits(pipelineState.pixelShader));
    if (pipeline == nullptr)
        pipeline = g_device->createGraphicsPipeline(desc);

#ifdef ASYNC_PSO_DEBUG
    --g_pipelinesCurrentlyCompiling;
#endif

    return pipeline;
}

static std::unique_ptr<RenderPipeline> TakePrecompiledPipeline(XXH64_hash_t hash)
{
    std::unique_lock lock(g_precompileMutex);
    const auto found = g_precompiledIndex.find(hash);
    if (found == g_precompiledIndex.end())
        return nullptr;

    auto& entry = g_precompiled[found->second];
    if (entry.status == PrecompiledPipeline::Status::Queued || entry.status == PrecompiledPipeline::Status::Taken)
    {
        entry.status = PrecompiledPipeline::Status::Taken; // the caller compiles it now
        return nullptr;
    }
    g_precompileDone.wait(lock, [&] { return entry.status == PrecompiledPipeline::Status::Done; });
    entry.status = PrecompiledPipeline::Status::Taken;
    return std::move(entry.pipeline);
}

// pipelines.bin: a header, then one record per pipeline: vertex and pixel shader hashes (shader
// cache entries; 0 = no pixel shader), the vertex declaration's elements with D3DDECL_END, and the
// PipelineState with its pointers zeroed. A header that does not match this build starts over.
struct PipelineFileHeader
{
    char magic[4] = { 'R', 'L', 'P', 'S' };
    uint32_t version = 1;
    uint32_t stateSize = sizeof(PipelineState);
};
static constexpr uint32_t kMaxRecordedElements = 64;
static FILE* g_pipelineFile;
static ankerl::unordered_dense::set<XXH64_hash_t> g_recordedPipelines; // record contents already in the file

static std::filesystem::path GetPipelineFilePath()
{
    return GetUserPath() / "pipelines.bin";
}

static bool SerializePipeline(const PipelineState& state, std::vector<uint8_t>& out)
{
    const auto* vs = state.vertexShader;
    const auto* ps = state.pixelShader;
    const auto* decl = state.vertexDeclaration;
    // Engine shaders and declarations without a cache entry cannot be rebuilt from a file.
    if (vs == nullptr || vs->shaderCacheEntry == nullptr || (ps != nullptr && ps->shaderCacheEntry == nullptr) ||
        decl == nullptr || decl->vertexElements == nullptr || decl->vertexElementCount == 0 || decl->vertexElementCount > kMaxRecordedElements)
    {
        return false;
    }

    PipelineState stripped = state;
    stripped.vertexShader = nullptr;
    stripped.pixelShader = nullptr;
    stripped.vertexDeclaration = nullptr;
    const uint64_t vsHash = vs->shaderCacheEntry->hash;
    const uint64_t psHash = ps != nullptr ? ps->shaderCacheEntry->hash : 0;
    const uint32_t elementCount = decl->vertexElementCount;

    out.clear();
    auto append = [&](const void* data, size_t size)
    {
        out.insert(out.end(), static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    };
    append(&vsHash, sizeof(vsHash));
    append(&psHash, sizeof(psHash));
    append(&elementCount, sizeof(elementCount));
    append(decl->vertexElements.get(), elementCount * sizeof(GuestVertexElement));
    append(&stripped, sizeof(stripped));
    return true;
}

// On the file writer's thread: the disk must not hold up the render thread.
static void WritePipelineRecord(const std::string& record)
{
    if (g_pipelineFile == nullptr)
    {
        static bool s_failed;
        if (s_failed)
            return;
        std::error_code ec;
        const auto path = GetPipelineFilePath();
        const bool fresh = !std::filesystem::exists(path, ec) || std::filesystem::file_size(path, ec) == 0;
        g_pipelineFile = fopen(path.string().c_str(), "ab");
        if (g_pipelineFile == nullptr)
        {
            s_failed = true;
            return;
        }
        if (fresh)
        {
            const PipelineFileHeader header;
            fwrite(&header, sizeof(header), 1, g_pipelineFile);
        }
    }
    fwrite(record.data(), record.size(), 1, g_pipelineFile);
    fflush(g_pipelineFile);
}

static void RecordPipeline(const PipelineState& state)
{
    thread_local std::vector<uint8_t> record;
    if (!SerializePipeline(state, record) || !g_recordedPipelines.insert(XXH3_64bits(record.data(), record.size())).second)
        return;
    os::file_writer::Queue(std::string(record.begin(), record.end()), WritePipelineRecord);
}

static RenderPipeline* CreateGraphicsPipelineInRenderThread(PipelineState pipelineState)
{
    SanitizePipelineState(pipelineState);

    XXH64_hash_t hash = XXH3_64bits(&pipelineState, sizeof(pipelineState));
    auto& pipeline = g_pipelines[hash];
    if (pipeline == nullptr)
    {
        const auto createStart = std::chrono::steady_clock::now();
        pipeline = TakePrecompiledPipeline(hash);
        if (pipeline != nullptr)
        {
            g_pipelinesPrecompiledUsed++;
        }
        else
        {
            pipeline = CreateGraphicsPipeline(pipelineState);
            RecordPipeline(pipelineState);
        }
        const uint64_t createNs = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - createStart).count());
        g_pipelineCreates++;
        g_pipelinesTotal++;
        g_pipelineCreateNs += createNs;
        if (createNs > g_pipelineCreateMaxNs.load())
            g_pipelineCreateMaxNs = createNs;

#ifdef ASYNC_PSO_DEBUG
        bool loading = *SWA::SGlobals::ms_IsLoading;

        if (loading)
            ++g_pipelinesCreatedAsynchronously;
        else
            ++g_pipelinesCreatedInRenderThread;

        pipeline->setName(fmt::format("{} {} {} {:X}", loading ? "ASYNC" : "",
            pipelineState.vertexShader->name, pipelineState.pixelShader != nullptr ? pipelineState.pixelShader->name : "<none>", hash));
        
        if (!loading)
        {
            std::lock_guard lock(g_debugMutex);
            g_pipelineDebugText = fmt::format(
                "PipelineState {:X}:\n"
                "  vertexShader: {}\n"
                "  pixelShader: {}\n"
                "  vertexDeclaration: {:X}\n"
                "  zEnable: {}\n"
                "  zWriteEnable: {}\n"
                "  stencilEnable: {}\n"
                "  stencilTwoSided: {}\n"
                "  srcBlend: {}\n"
                "  destBlend: {}\n"
                "  cullMode: {}\n"
                "  frontFace: {}\n"
                "  zFunc: {}\n"
                "  stencilFunc: {}\n"
                "  stencilFail: {}\n"
                "  stencilZFail: {}\n"
                "  stencilPass: {}\n"
                "  stencilFuncCCW: {}\n"
                "  stencilFailCCW: {}\n"
                "  stencilZFailCCW: {}\n"
                "  stencilPassCCW: {}\n"
                "  stencilMask: {}\n"
                "  stencilWriteMask: {}\n"
                "  stencilRef: {}\n"
                "  alphaBlendEnable: {}\n"
                "  blendOp: {}\n"
                "  slopeScaledDepthBias: {}\n"
                "  depthBias: {}\n"
                "  srcBlendAlpha: {}\n"
                "  destBlendAlpha: {}\n"
                "  blendOpAlpha: {}\n"
                "  colorWriteEnable: {:X}\n"
                "  primitiveTopology: {}\n"
                "  vertexStrides[0]: {}\n"
                "  vertexStrides[1]: {}\n"
                "  vertexStrides[2]: {}\n"
                "  vertexStrides[3]: {}\n"
                "  renderTargetFormat: {}\n"
                "  depthStencilFormat: {}\n"
                "  sampleCount: {}\n"
                "  enableAlphaToCoverage: {}\n"
                "  specConstants: {:X}\n",
                hash,
                pipelineState.vertexShader->name,
                pipelineState.pixelShader != nullptr ? pipelineState.pixelShader->name : "<none>",
                reinterpret_cast<size_t>(pipelineState.vertexDeclaration),
                pipelineState.zEnable,
                pipelineState.zWriteEnable,
                pipelineState.stencilEnable,
                pipelineState.stencilTwoSided,
                magic_enum::enum_name(pipelineState.srcBlend),
                magic_enum::enum_name(pipelineState.destBlend),
                magic_enum::enum_name(pipelineState.cullMode),
                magic_enum::enum_name(pipelineState.frontFace),
                magic_enum::enum_name(pipelineState.zFunc),
                magic_enum::enum_name(pipelineState.stencilFunc),
                magic_enum::enum_name(pipelineState.stencilFail),
                magic_enum::enum_name(pipelineState.stencilZFail),
                magic_enum::enum_name(pipelineState.stencilPass),
                magic_enum::enum_name(pipelineState.stencilFuncCCW),
                magic_enum::enum_name(pipelineState.stencilFailCCW),
                magic_enum::enum_name(pipelineState.stencilZFailCCW),
                magic_enum::enum_name(pipelineState.stencilPassCCW),
                pipelineState.stencilMask,
                pipelineState.stencilWriteMask,
                pipelineState.stencilRef,
                pipelineState.alphaBlendEnable,
                magic_enum::enum_name(pipelineState.blendOp),
                pipelineState.slopeScaledDepthBias,
                pipelineState.depthBias,
                magic_enum::enum_name(pipelineState.srcBlendAlpha),
                magic_enum::enum_name(pipelineState.destBlendAlpha),
                magic_enum::enum_name(pipelineState.blendOpAlpha),
                pipelineState.colorWriteEnable,
                magic_enum::enum_name(pipelineState.primitiveTopology),
                pipelineState.vertexStrides[0],
                pipelineState.vertexStrides[1],
                pipelineState.vertexStrides[2],
                pipelineState.vertexStrides[3],
                magic_enum::enum_name(pipelineState.renderTargetFormat),
                magic_enum::enum_name(pipelineState.depthStencilFormat),
                pipelineState.sampleCount,
                pipelineState.enableAlphaToCoverage,
                pipelineState.specConstants)
                + g_pipelineDebugText;
        }
#endif

#ifdef PSO_CACHING
        std::lock_guard lock(g_pipelineCacheMutex);
        g_pipelineStatesToCache.emplace(hash, pipelineState);
#endif
    }
    
    return pipeline.get();
}

static RenderTextureAddressMode ConvertTextureAddressMode(size_t value)
{
    switch (value)
    {
    case D3DTADDRESS_WRAP:
        return RenderTextureAddressMode::WRAP;
    case D3DTADDRESS_MIRROR:
        return RenderTextureAddressMode::MIRROR;
    case D3DTADDRESS_CLAMP:
        return RenderTextureAddressMode::CLAMP;
    case D3DTADDRESS_MIRRORONCE:
        return RenderTextureAddressMode::MIRROR_ONCE;
    case D3DTADDRESS_BORDER:
        return RenderTextureAddressMode::BORDER;
    default:
        assert(false && "Unknown texture address mode");
        return RenderTextureAddressMode::UNKNOWN;
    }
}

static RenderFilter ConvertTextureFilter(uint32_t value)
{
    switch (value)
    {
    case D3DTEXF_POINT:
    case D3DTEXF_NONE:
        return RenderFilter::NEAREST;
    case D3DTEXF_LINEAR:
        return RenderFilter::LINEAR;
    default:
        assert(false && "Unknown texture filter");
        return RenderFilter::UNKNOWN;
    }
}

static RenderBorderColor ConvertBorderColor(uint32_t value)
{
    switch (value)
    {
    case 0:
        return RenderBorderColor::TRANSPARENT_BLACK;
    case 1:
        return RenderBorderColor::OPAQUE_WHITE;
    default:
        assert(false && "Unknown border color");
        return RenderBorderColor::UNKNOWN;
    }
}

struct LocalRenderCommandQueue
{
    RenderCommand commands[20];
    uint32_t count = 0;

    // A full queue goes to the render queue first (same thread, so the order holds). A draw of the
    // Xenos bridge can need more than 20: the state flush alone is up to 19 (booleans, 16 samplers,
    // vertex and pixel constants), then temporal AA's constant restore, the edge AA state, the
    // draw and the TAA pass. The old assert is compiled out, so the excess was written past the
    // array onto the stack and submitted as commands: garbage pointers crashing the render thread.
    RenderCommand& enqueue()
    {
        if (count == std::size(commands))
        {
            static std::atomic<uint32_t> s_full = 0;
            if (s_full++ < 5)
                LOGF_IMPL(Utility, "Video", "local render command queue full ({} commands): submitted early", count);
            submit();
        }
        return commands[count++];
    }

    void submit()
    {
        g_renderQueue.enqueue_bulk(commands, count);
        count = 0;
    }
};

static void FlushRenderStateForMainThread(GuestDevice* device, LocalRenderCommandQueue& queue)
{
    constexpr size_t BOOL_MASK = 0x2ull;
    if ((device->dirtyFlags[3].get() & BOOL_MASK) != 0)
    {
        auto& cmd = queue.enqueue();
        cmd.type = RenderCommandType::SetBooleans;
        // Bool b<i> of a shader is bit i (vertex) / 16 + i (pixel) of g_Booleans (XenosRecomp). GTA IV
        // uses b8, b9 and b11 too (vehicle badges/chrome "switchOn", tyre deformation, ped bone
        // damage); masking to 8 bits per stage read them as false.
        cmd.setBooleans.booleans = (device->vertexShaderBoolConstants[0].get() & 0xFFFF) | ((device->pixelShaderBoolConstants[0].get() & 0xFFFF) << 16);

        device->dirtyFlags[3] = device->dirtyFlags[3].get() & ~BOOL_MASK;
    }

    for (uint32_t i = 0; i < 16; i++)
    {
        const size_t mask = 0x8000000000000000ull >> (i + 20);
        if (device->dirtyFlags[2].get() & mask)
        {
            auto& cmd = queue.enqueue();
            cmd.type = RenderCommandType::SetSamplerState;
            cmd.setSamplerState.index = i;
            cmd.setSamplerState.data0 = device->samplerStates[i].data[0];
            cmd.setSamplerState.data3 = device->samplerStates[i].data[3];
            cmd.setSamplerState.data5 = device->samplerStates[i].data[5];

            device->dirtyFlags[2] = device->dirtyFlags[2].get() & ~mask;
        }
    }

    // One command per contiguous run of dirty blocks. A shadow caster writes the world matrix
    // (block 0) and gShadowMatrix (block 15); the old span uploaded the 14 blocks between them too.
    auto enqueueRuns = [&](uint64_t dirtyFlags, int maxBlock, const uint32_t* constants, bool vertex)
    {
        while (dirtyFlags != 0)
        {
            const int start = std::countl_zero(dirtyFlags);
            if (start >= maxBlock)
                break;
            const int run = std::min<int>(std::countl_one(dirtyFlags << start), maxBlock - start);
            const uint32_t index = uint32_t(start) * 16;
            const uint32_t size = uint32_t(run) * 64;
            auto& cmd = queue.enqueue();
            if (vertex)
            {
                cmd.type = RenderCommandType::SetVertexShaderConstants;
                cmd.setVertexShaderConstants.memory = g_intermediaryUploadAllocator.allocate(constants + index, size);
                cmd.setVertexShaderConstants.index = index;
                cmd.setVertexShaderConstants.size = size;
            }
            else
            {
                cmd.type = RenderCommandType::SetPixelShaderConstants;
                cmd.setPixelShaderConstants.memory = g_intermediaryUploadAllocator.allocate(constants + index, size);
                cmd.setPixelShaderConstants.index = index;
                cmd.setPixelShaderConstants.size = size;
            }
            const int consumed = start + run;
            dirtyFlags = consumed >= 64 ? 0 : dirtyFlags & ((1ull << (64 - consumed)) - 1);
        }
    };
    if (const uint64_t dirtyFlags = device->dirtyFlags[0].get())
    {
        enqueueRuns(dirtyFlags, 64, device->vertexShaderFloatConstants, true);
        device->dirtyFlags[0] = 0;
    }
    if (const uint64_t dirtyFlags = device->dirtyFlags[1].get())
    {
        enqueueRuns(dirtyFlags, 56, device->pixelShaderFloatConstants, false);
        device->dirtyFlags[1] = 0;
    }
}

static void ProcSetBooleans(const RenderCommand& cmd)
{
    SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.booleans, cmd.setBooleans.booleans);
}

// The last sampler state of each slot (pixel 0-15, vertex 16-19), replayed when the anisotropic
// filtering setting changes (Pause > Display) so it applies without waiting for the game to set
// every sampler again.
static RenderCommand g_lastSamplerStates[20]{};
static void ProcSetSamplerState(const RenderCommand& cmd);

static void ApplyAnisotropyChange()
{
    static uint32_t s_anisotropy = Config::AnisotropicFiltering;
    if (s_anisotropy == Config::AnisotropicFiltering)
        return;
    s_anisotropy = Config::AnisotropicFiltering;
    for (const RenderCommand& cmd : g_lastSamplerStates)
        if (cmd.type == RenderCommandType::SetSamplerState)
            ProcSetSamplerState(cmd);
}

static void ProcSetSamplerState(const RenderCommand& cmd)
{
    const auto& args = cmd.setSamplerState;
    g_lastSamplerStates[args.index] = cmd;

    const auto addressU = ConvertTextureAddressMode((args.data0 >> 10) & 0x7);
    const auto addressV = ConvertTextureAddressMode((args.data0 >> 13) & 0x7);
    const auto addressW = ConvertTextureAddressMode((args.data0 >> 16) & 0x7);
    auto magFilter = ConvertTextureFilter((args.data3 >> 19) & 0x3);
    auto minFilter = ConvertTextureFilter((args.data3 >> 21) & 0x3);
    auto mipFilter = ConvertTextureFilter((args.data3 >> 23) & 0x3);
    const auto borderColor = ConvertBorderColor(args.data5 & 0x3);

    bool anisotropyEnabled = Config::AnisotropicFiltering > 0 && mipFilter == RenderFilter::LINEAR;
    if (anisotropyEnabled)
    {
        magFilter = RenderFilter::LINEAR;
        minFilter = RenderFilter::LINEAR;
    }

    auto& samplerDesc = g_samplerDescs[args.index];

    bool dirty = false;

    SetDirtyValue(dirty, samplerDesc.addressU, addressU);
    SetDirtyValue(dirty, samplerDesc.addressV, addressV);
    SetDirtyValue(dirty, samplerDesc.addressW, addressW);
    SetDirtyValue(dirty, samplerDesc.minFilter, minFilter);
    SetDirtyValue(dirty, samplerDesc.magFilter, magFilter);
    SetDirtyValue(dirty, samplerDesc.mipmapMode, RenderMipmapMode(mipFilter));
    SetDirtyValue(dirty, samplerDesc.maxAnisotropy, anisotropyEnabled ? Config::AnisotropicFiltering : 16u);
    SetDirtyValue(dirty, samplerDesc.anisotropyEnabled, anisotropyEnabled);
    SetDirtyValue(dirty, samplerDesc.borderColor, borderColor);

    if (dirty)
    {
        auto& [descriptorIndex, sampler] = g_samplerStates[XXH3_64bits(&samplerDesc, sizeof(RenderSamplerDesc))];
        if (descriptorIndex == NULL)
        {
            descriptorIndex = g_samplerStates.size();
            sampler = g_device->createSampler(samplerDesc);

            g_samplerDescriptorSet->setSampler(descriptorIndex - 1, sampler.get());
        }

        SetDirtyValue(g_dirtyStates.sharedConstants, SharedSamplerIndex(args.index), descriptorIndex - 1);
    }
}

static void ProcSetVertexShaderConstants(const RenderCommand& cmd)
{
    auto& args = cmd.setVertexShaderConstants;
    assert((args.index * sizeof(uint32_t) + args.size) <= sizeof(g_vertexShaderConstants));
    // The game rewrites gShadowMatrix on every caster. Identical bytes stay in the host copy and
    // the draw does not upload.
    if (args.size == 0 || memcmp(&g_vertexShaderConstants[args.index], args.memory, args.size) == 0)
        return;

    memcpy(&g_vertexShaderConstants[args.index], args.memory, args.size);
    ByteSwapConstants(g_vertexShaderConstantsHost + args.index, g_vertexShaderConstants + args.index, args.size);
    g_renderCounters.vsSwapBytes += args.size;
    g_vertexConstantsHostReady = true;
    g_dirtyStates.vertexShaderConstants = true;
}

static void ProcSetPixelShaderConstants(const RenderCommand& cmd)
{
    auto& args = cmd.setPixelShaderConstants;
    assert((args.index * sizeof(uint32_t) + args.size) <= sizeof(g_pixelShaderConstants));
    if (args.size == 0 || memcmp(&g_pixelShaderConstants[args.index], args.memory, args.size) == 0)
        return;

    memcpy(&g_pixelShaderConstants[args.index], args.memory, args.size);
    ByteSwapConstants(g_pixelShaderConstantsHost + args.index, g_pixelShaderConstants + args.index, args.size);
    g_renderCounters.psSwapBytes += args.size;
    g_pixelConstantsHostReady = true;
    g_dirtyStates.pixelShaderConstants = true;
}

static void ProcAddPipeline(const RenderCommand& cmd)
{
    auto& args = cmd.addPipeline;
    auto& pipeline = g_pipelines[args.hash];

    if (pipeline == nullptr)
    {
        pipeline = std::unique_ptr<RenderPipeline>(args.pipeline);
#ifdef ASYNC_PSO_DEBUG
        ++g_pipelinesCreatedAsynchronously;
#endif
    }
    else
    {
#ifdef ASYNC_PSO_DEBUG
        ++g_pipelinesDropped;
#endif
        delete args.pipeline;
    }
}

static constexpr int32_t COMMON_DEPTH_BIAS_VALUE = int32_t((1 << 24) * 0.002f);
static constexpr float COMMON_SLOPE_SCALED_DEPTH_BIAS_VALUE = 1.0f;

static void FlushRenderStateForRenderThread()
{
    const bool extraTargetWrites = (g_extraRenderTargets[0] != nullptr && g_pipelineState.extraColorWriteEnable[0] != 0) ||
        (g_extraRenderTargets[1] != nullptr && g_pipelineState.extraColorWriteEnable[1] != 0) ||
        (g_extraRenderTargets[2] != nullptr && g_pipelineState.extraColorWriteEnable[2] != 0);
    auto renderTarget = (g_pipelineState.colorWriteEnable || extraTargetWrites) ? g_renderTarget : nullptr;
    auto depthStencil = g_pipelineState.zEnable || g_pipelineState.stencilEnable ? g_depthStencil : nullptr;

    bool foundAny = PopulateBarriersForStretchRect(renderTarget, depthStencil);

    for (const auto surface : g_pendingResolves)
    {
        bool isDepthStencil = RenderFormatIsDepth(surface->format);
        foundAny |= PopulateBarriersForStretchRect(isDepthStencil ? nullptr : surface, isDepthStencil ? surface : nullptr);
    }

    if (foundAny)
    {
        FlushBarriers();
        ExecutePendingStretchRectCommands(renderTarget, depthStencil);

        for (const auto surface : g_pendingResolves)
        {
            bool isDepthStencil = RenderFormatIsDepth(surface->format);
            ExecutePendingStretchRectCommands(isDepthStencil ? nullptr : surface, isDepthStencil ? surface : nullptr);
        }
    }

    if (!g_pendingResolves.empty())
        g_pendingResolves.clear();

    // Extra render targets: flush pending resolves that alias them, then make them writable.
    for (auto* extra : g_extraRenderTargets)
    {
        if (extra != nullptr && renderTarget != nullptr && PopulateBarriersForStretchRect(extra, nullptr))
        {
            FlushBarriers();
            ExecutePendingStretchRectCommands(extra, nullptr);
        }
        if (renderTarget != nullptr)
            AddBarrier(extra, RenderTextureLayout::COLOR_WRITE);
    }

    AddBarrier(renderTarget, RenderTextureLayout::COLOR_WRITE);
    AddBarrier(depthStencil, RenderTextureLayout::DEPTH_WRITE);
    // Debug: every draw is its own render pass (loadOp LOAD, no subpass dependencies) and texture
    // barriers are only emitted on layout changes, so successive depth/stencil attachment accesses
    // get no memory dependency. RELIBERTY_XENOS_DEPTH_BARRIER forces a same-layout depth/stencil
    // barrier for every draw that binds one (A/B for an attachment hazard).
    static const bool s_depthBarrier = Debug::Get("XENOS_DEPTH_BARRIER") != nullptr;
    if (s_depthBarrier && depthStencil != nullptr && depthStencil->texture != nullptr)
        g_barrierMap[depthStencil->texture] = RenderTextureLayout::DEPTH_WRITE;

    FlushBarriers();

    // The framebuffer leaves out the depth target of a draw with depth and stencil off (and the
    // colour target of one without colour writes), as SanitizePipelineState does for the pipeline,
    // so it must be picked again when that changes, not only when the bound surfaces do. A
    // depth-tested draw after a depth-less one on the same surfaces kept the colour-only
    // framebuffer, its pipeline did not match the render pass and RADV drew nothing (the boat
    // spray blinked). RELIBERTY_XENOS_KEEP_FRAMEBUFFER restores the old rule (A/B).
    static const bool s_keepFramebuffer = Debug::Get("XENOS_KEEP_FRAMEBUFFER") != nullptr;
    static GuestSurface* s_framebufferColor = nullptr;
    static GuestSurface* s_framebufferDepth = nullptr;
    if (!s_keepFramebuffer && (renderTarget != s_framebufferColor || depthStencil != s_framebufferDepth))
        g_dirtyStates.renderTargetAndDepthStencil = true;
    s_framebufferColor = renderTarget;
    s_framebufferDepth = depthStencil;

    SetFramebuffer(renderTarget, depthStencil, false);
    // Debug: RELIBERTY_XENOS_FORCE_VIEWPORT re-sends the dynamic viewport and scissor for every
    // draw (internal passes set their own; A/B for a stale dynamic state).
    static const bool s_forceViewport = Debug::Get("XENOS_FORCE_VIEWPORT") != nullptr;
    if (s_forceViewport)
    {
        g_dirtyStates.viewport = true;
        g_dirtyStates.scissorRect = true;
    }
    FlushViewport();

    auto& commandList = g_commandLists[g_frame];

    // D3D12 resets depth bias values to the pipeline values, even if they are dynamic.
    // We can reduce unnecessary calls by making common depth bias values part of the pipeline.
    if (g_capabilities.dynamicDepthBias && g_backend == Backend::D3D12)
    {
        bool useDepthBias = (g_depthBias != 0) || (g_slopeScaledDepthBias != 0.0f);

        int32_t depthBias = useDepthBias ? COMMON_DEPTH_BIAS_VALUE : 0;
        float slopeScaledDepthBias = useDepthBias ? COMMON_SLOPE_SCALED_DEPTH_BIAS_VALUE : 0.0f;

        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.depthBias, depthBias);
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.slopeScaledDepthBias, slopeScaledDepthBias);
    }

    ++g_renderCounters.flushes;
    if (g_dirtyStates.pipelineState)
    {
        ++g_renderCounters.pipelineBinds;
        RenderPipeline* pipeline = CreateGraphicsPipelineInRenderThread(g_pipelineState);
        commandList->setPipeline(pipeline);

        if (pipeline != nullptr && pipeline->dynamicGraphicsState())
        {
            RenderDynamicGraphicsState dyn;
            dyn.depthEnabled = g_pipelineState.zEnable;
            dyn.depthWriteEnabled = g_pipelineState.zWriteEnable;
            dyn.depthFunction = g_pipelineState.zFunc;
            dyn.stencilEnabled = g_pipelineState.stencilEnable;
            dyn.stencilReadMask = g_pipelineState.stencilMask;
            dyn.stencilWriteMask = g_pipelineState.stencilWriteMask;
            dyn.stencilReference = g_pipelineState.stencilRef;
            dyn.stencilBackReadMask = g_pipelineState.stencilMaskBack;
            dyn.stencilBackWriteMask = g_pipelineState.stencilWriteMaskBack;
            dyn.stencilBackReference = g_pipelineState.stencilRefBack;
            dyn.stencilFrontFace.compareFunction = g_pipelineState.stencilFunc;
            dyn.stencilFrontFace.failOp = g_pipelineState.stencilFail;
            dyn.stencilFrontFace.depthFailOp = g_pipelineState.stencilZFail;
            dyn.stencilFrontFace.passOp = g_pipelineState.stencilPass;
            if (g_pipelineState.stencilTwoSided)
            {
                dyn.stencilBackFace.compareFunction = g_pipelineState.stencilFuncCCW;
                dyn.stencilBackFace.failOp = g_pipelineState.stencilFailCCW;
                dyn.stencilBackFace.depthFailOp = g_pipelineState.stencilZFailCCW;
                dyn.stencilBackFace.passOp = g_pipelineState.stencilPassCCW;
            }
            else
            {
                dyn.stencilBackFace = dyn.stencilFrontFace;
            }
            dyn.cullMode = g_pipelineState.cullMode;
            dyn.frontFace = g_pipelineState.frontFace;
            commandList->setDynamicGraphicsState(dyn);
        }

        // D3D12 resets the depth bias values. Check if they need to be set again.
        if (g_capabilities.dynamicDepthBias && g_backend == Backend::D3D12)
            g_dirtyStates.depthBias = (g_depthBias != g_pipelineState.depthBias) || (g_slopeScaledDepthBias != g_pipelineState.slopeScaledDepthBias);
    }

    if (g_dirtyStates.depthBias && g_capabilities.dynamicDepthBias)
        commandList->setDepthBias(g_depthBias, 0.0f, g_slopeScaledDepthBias);

    if (g_dirtyStates.vertexShaderConstants)
    {
        // The command list is new each frame, so the first draw rebinds even when nothing changed.
        // Later draws upload only because a register changed; the host copy already holds the rest.
        if (!g_vertexConstantsHostReady)
        {
            ByteSwapConstants(g_vertexShaderConstantsHost, g_vertexShaderConstants, sizeof(g_vertexShaderConstants));
            g_vertexConstantsHostReady = true;
            g_renderCounters.vsSwapBytes += sizeof(g_vertexShaderConstants);
        }
        auto vertexShaderConstants = g_uploadAllocators[g_frame].allocate<false>(g_vertexShaderConstantsHost, uint32_t(sizeof(g_vertexShaderConstantsHost)), 0x100);
        SetRootDescriptor(vertexShaderConstants, 0);
        ++g_renderCounters.vsUploads;
    }

    if (g_dirtyStates.pixelShaderConstants)
    {
        if (!g_pixelConstantsHostReady)
        {
            ByteSwapConstants(g_pixelShaderConstantsHost, g_pixelShaderConstants, sizeof(g_pixelShaderConstants));
            g_pixelConstantsHostReady = true;
            g_renderCounters.psSwapBytes += sizeof(g_pixelShaderConstants);
        }
        auto pixelShaderConstants = g_uploadAllocators[g_frame].allocate<false>(g_pixelShaderConstantsHost, uint32_t(sizeof(g_pixelShaderConstantsHost)), 0x100);
        SetRootDescriptor(pixelShaderConstants, 1);
        ++g_renderCounters.psUploads;
    }

    if (g_dirtyStates.sharedConstants)
    {
        auto sharedConstants = g_uploadAllocators[g_frame].allocate<false>(&g_sharedConstants, sizeof(g_sharedConstants), 0x100);
        SetRootDescriptor(sharedConstants, 2);
        ++g_renderCounters.sharedUploads;
    }

    if (g_dirtyStates.vertexStreamFirst <= g_dirtyStates.vertexStreamLast)
    {
        ++g_renderCounters.vertexBinds;
        commandList->setVertexBuffers(
            g_dirtyStates.vertexStreamFirst,
            g_vertexBufferViews + g_dirtyStates.vertexStreamFirst,
            g_dirtyStates.vertexStreamLast - g_dirtyStates.vertexStreamFirst + 1,
            g_inputSlots + g_dirtyStates.vertexStreamFirst);
    }

    if (g_dirtyStates.indices && (g_backend == Backend::D3D12 || g_indexBufferView.buffer.ref != nullptr))
    {
        ++g_renderCounters.indexBinds;
        commandList->setIndexBuffer(&g_indexBufferView);
    }

    g_dirtyStates = DirtyStates(false);
}

static RenderPrimitiveTopology ConvertPrimitiveType(uint32_t primitiveType)
{
    switch (primitiveType)
    {
    case D3DPT_POINTLIST:
        return RenderPrimitiveTopology::POINT_LIST;
    case D3DPT_LINELIST:
        return RenderPrimitiveTopology::LINE_LIST;
    case D3DPT_LINESTRIP:
        return RenderPrimitiveTopology::LINE_STRIP;
    case D3DPT_TRIANGLELIST:
    case D3DPT_QUADLIST:
        return RenderPrimitiveTopology::TRIANGLE_LIST;
    case D3DPT_TRIANGLESTRIP:
        return RenderPrimitiveTopology::TRIANGLE_STRIP;
    case D3DPT_TRIANGLEFAN:
        return g_capabilities.triangleFan ? RenderPrimitiveTopology::TRIANGLE_FAN : RenderPrimitiveTopology::TRIANGLE_LIST;
    default:
        assert(false && "Unknown primitive type");
        return RenderPrimitiveTopology::UNKNOWN;
    }
}

static void SetPrimitiveType(uint32_t primitiveType)
{
    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.primitiveTopology, ConvertPrimitiveType(primitiveType));
}

static void DrawPrimitive(GuestDevice* device, uint32_t primitiveType, uint32_t startVertex, uint32_t primitiveCount) 
{
    static uint32_t s_drawPrimitiveCount = 0;
    ++s_drawPrimitiveCount;
    if (s_drawPrimitiveCount <= 10 || (s_drawPrimitiveCount % 5000) == 0)
    {
        LOGF_WARNING("DrawPrimitive #{} type={} startVertex={} primCount={}", s_drawPrimitiveCount, primitiveType, startVertex, primitiveCount);
    }

    LocalRenderCommandQueue queue;
    FlushRenderStateForMainThread(device, queue);

    auto& cmd = queue.enqueue();
    cmd.type = RenderCommandType::DrawPrimitive;
    cmd.drawPrimitive.primitiveType = primitiveType;
    cmd.drawPrimitive.startVertex = startVertex;
    cmd.drawPrimitive.primitiveCount = primitiveCount;

    queue.submit();
}

static void ProcDrawPrimitive(const RenderCommand& cmd)
{
    const auto& args = cmd.drawPrimitive;

    SetPrimitiveType(args.primitiveType);

    FlushRenderStateForRenderThread();

    auto& commandList = g_commandLists[g_frame];
    commandList->drawInstanced(args.primitiveCount, 1, args.startVertex, 0);
}

static void DrawIndexedPrimitive(GuestDevice* device, uint32_t primitiveType, int32_t baseVertexIndex, uint32_t minVertexIndex,
    uint32_t numVertices, uint32_t startIndex, uint32_t primitiveCount)
{
    static uint32_t s_drawIndexedPrimitiveCount = 0;
    ++s_drawIndexedPrimitiveCount;
    if (s_drawIndexedPrimitiveCount <= 10 || (s_drawIndexedPrimitiveCount % 5000) == 0)
    {
        LOGF_WARNING("DrawIndexedPrimitive #{} type={} baseVtx={} minVtx={} numVtx={} startIdx={} primCount={}",
            s_drawIndexedPrimitiveCount, primitiveType, baseVertexIndex, minVertexIndex, numVertices, startIndex, primitiveCount);
    }

    LocalRenderCommandQueue queue;
    FlushRenderStateForMainThread(device, queue);

    auto& cmd = queue.enqueue();
    cmd.type = RenderCommandType::DrawIndexedPrimitive;
    cmd.drawIndexedPrimitive.primitiveType = primitiveType;
    cmd.drawIndexedPrimitive.baseVertexIndex = baseVertexIndex;
    cmd.drawIndexedPrimitive.startIndex = startIndex;
    cmd.drawIndexedPrimitive.primCount = primitiveCount;

    queue.submit();
}

static void ProcDrawIndexedPrimitive(const RenderCommand& cmd)
{
    const auto& args = cmd.drawIndexedPrimitive;

    SetPrimitiveType(args.primitiveType);
    FlushRenderStateForRenderThread();

    g_commandLists[g_frame]->drawIndexedInstanced(args.primCount, 1, args.startIndex, args.baseVertexIndex, 0);
}

static void DrawPrimitiveUP(GuestDevice* device, uint32_t primitiveType, uint32_t primitiveCount, void* vertexStreamZeroData, uint32_t vertexStreamZeroStride)
{
    LocalRenderCommandQueue queue;
    FlushRenderStateForMainThread(device, queue);

    auto& cmd = queue.enqueue();
    cmd.type = RenderCommandType::DrawPrimitiveUP;
    cmd.drawPrimitiveUP.primitiveType = primitiveType;
    cmd.drawPrimitiveUP.primitiveCount = primitiveCount;
    cmd.drawPrimitiveUP.vertexStreamZeroData = g_intermediaryUploadAllocator.allocate(vertexStreamZeroData, primitiveCount * vertexStreamZeroStride);
    cmd.drawPrimitiveUP.vertexStreamZeroSize = primitiveCount * vertexStreamZeroStride;
    cmd.drawPrimitiveUP.vertexStreamZeroStride = vertexStreamZeroStride;
    cmd.drawPrimitiveUP.csdFilterState = g_csdFilterState;
    
    queue.submit();
}

static void ProcDrawPrimitiveUP(const RenderCommand& cmd)
{
    const auto& args = cmd.drawPrimitiveUP;

    SetPrimitiveType(args.primitiveType);
    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.vertexStrides[0], uint8_t(args.vertexStreamZeroStride));

    auto allocation = g_uploadAllocators[g_frame].allocate<true>(reinterpret_cast<const uint32_t*>(args.vertexStreamZeroData), args.vertexStreamZeroSize, 0x4);

    auto& vertexBufferView = g_vertexBufferViews[0];
    vertexBufferView.size = args.primitiveCount * args.vertexStreamZeroStride;
    vertexBufferView.buffer = allocation.buffer->at(allocation.offset);
    g_inputSlots[0].stride = args.vertexStreamZeroStride;
    g_dirtyStates.vertexStreamFirst = 0;

    uint32_t indexCount = 0;

    if (args.primitiveType == D3DPT_QUADLIST)
        indexCount = g_quadIndexData.prepare(args.primitiveCount);
    else if (!g_capabilities.triangleFan && args.primitiveType == D3DPT_TRIANGLEFAN)
        indexCount = g_triangleFanIndexData.prepare(args.primitiveCount);

    if (args.csdFilterState != CsdFilterState::Unknown &&
        (g_pipelineState.pixelShader == g_csdShader || g_pipelineState.pixelShader == g_csdFilterShader.get()))
    {
        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.pixelShader,
            args.csdFilterState == CsdFilterState::On ? g_csdFilterShader.get() : g_csdShader);
    }

    FlushRenderStateForRenderThread();

    if (indexCount != 0)
        g_commandLists[g_frame]->drawIndexedInstanced(indexCount, 1, 0, 0, 0);
    else
        g_commandLists[g_frame]->drawInstanced(args.primitiveCount, 1, 0, 0);
}

static const char* ConvertDeclUsage(uint32_t usage)
{
    switch (usage)
    {
    case D3DDECLUSAGE_POSITION:
        return "POSITION";
    case D3DDECLUSAGE_BLENDWEIGHT:
        return "BLENDWEIGHT";
    case D3DDECLUSAGE_BLENDINDICES:
        return "BLENDINDICES";
    case D3DDECLUSAGE_NORMAL:
        return "NORMAL";
    case D3DDECLUSAGE_PSIZE:
        return "PSIZE";
    case D3DDECLUSAGE_TEXCOORD:
        return "TEXCOORD";
    case D3DDECLUSAGE_TANGENT:
        return "TANGENT";
    case D3DDECLUSAGE_BINORMAL:
        return "BINORMAL";
    case D3DDECLUSAGE_TESSFACTOR:
        return "TESSFACTOR";
    case D3DDECLUSAGE_POSITIONT:
        return "POSITIONT";
    case D3DDECLUSAGE_COLOR:
        return "COLOR";
    case D3DDECLUSAGE_FOG:
        return "FOG";
    case D3DDECLUSAGE_DEPTH:
        return "DEPTH";
    case D3DDECLUSAGE_SAMPLE:
        return "SAMPLE";
    default:
        assert(false && "Unknown usage");
        return "UNKNOWN";
    }
}

static RenderFormat ConvertDeclType(uint32_t type)
{
    switch (type)
    {
    case D3DDECLTYPE_FLOAT1:
        return RenderFormat::R32_FLOAT;
    case D3DDECLTYPE_FLOAT2:
        return RenderFormat::R32G32_FLOAT;
    case D3DDECLTYPE_FLOAT3:
        return RenderFormat::R32G32B32_FLOAT;
    case D3DDECLTYPE_FLOAT4:
        return RenderFormat::R32G32B32A32_FLOAT;
    case D3DDECLTYPE_D3DCOLOR:
        return RenderFormat::B8G8R8A8_UNORM;
    case D3DDECLTYPE_UBYTE4:
    case D3DDECLTYPE_UBYTE4_2:
        return RenderFormat::R8G8B8A8_UINT;
    case D3DDECLTYPE_SHORT2:
        return RenderFormat::R16G16_SINT;
    case D3DDECLTYPE_SHORT4:
        return RenderFormat::R16G16B16A16_SINT;
    case D3DDECLTYPE_UBYTE4N:
    case D3DDECLTYPE_UBYTE4N_2:
        return RenderFormat::R8G8B8A8_UNORM;
    case D3DDECLTYPE_SHORT2N:
        return RenderFormat::R16G16_SNORM;
    case D3DDECLTYPE_SHORT4N:
        return RenderFormat::R16G16B16A16_SNORM;
    case D3DDECLTYPE_USHORT2N:
        return RenderFormat::R16G16_UNORM;
    case D3DDECLTYPE_USHORT4N:
        return RenderFormat::R16G16B16A16_UNORM;
    case D3DDECLTYPE_UINT1:
        return RenderFormat::R32_UINT;
    case D3DDECLTYPE_DEC3N_2:
    case D3DDECLTYPE_DEC3N_3:
        return RenderFormat::R32_UINT;
    case XENOS_DECLTYPE_DEC3N_AS_BYTE4N:
    {
        // Xenos k_2_10_10_10 has the A2B10G10R10 bit layout, so after the upload's 32-bit byte swap
        // it is fetched natively at full precision (character texture coordinates use it, and
        // 8-bit components smeared their textures). RELIBERTY_XENOS_DEC3N_BYTE4N restores the old
        // per-draw conversion to R8G8B8A8_SNORM.
        static const bool s_byte4n = Debug::Get("XENOS_DEC3N_BYTE4N") != nullptr;
        return s_byte4n ? RenderFormat::R8G8B8A8_SNORM : RenderFormat::R10G10B10A2_SNORM;
    }
    case D3DDECLTYPE_FLOAT16_2:
        return RenderFormat::R16G16_FLOAT;
    case D3DDECLTYPE_FLOAT16_4:
        return RenderFormat::R16G16B16A16_FLOAT;
    default:
        assert(false && "Unknown type");
        return RenderFormat::UNKNOWN;
    }
}

static GuestVertexDeclaration* CreateVertexDeclarationWithoutAddRef(GuestVertexElement* vertexElements) 
{
    size_t vertexElementCount = 0;
    auto vertexElement = vertexElements;

    while (vertexElement->stream != 0xFF && vertexElement->type != D3DDECLTYPE_UNUSED)
    {
        vertexElement->padding = 0;
        ++vertexElement;
        ++vertexElementCount;
    }

    vertexElement->padding = 0; // Clear the padding in D3DDECL_END() 

    std::lock_guard lock(g_vertexDeclarationMutex);

    XXH64_hash_t hash = XXH3_64bits(vertexElements, vertexElementCount * sizeof(GuestVertexElement));
    auto& vertexDeclaration = g_vertexDeclarations[hash];

    if (vertexDeclaration == nullptr)
    {
        vertexDeclaration = g_userHeap.AllocPhysical<GuestVertexDeclaration>(ResourceType::VertexDeclaration);
        vertexDeclaration->hash = hash;

        static std::vector<RenderInputElement> inputElements;
        inputElements.clear();

        struct Location
        {
            uint32_t usage;
            uint32_t usageIndex;
            uint32_t location;
        };

        // Should match the locations defined in XenosRecomp.
        constexpr Location locations[] =
        {
            { D3DDECLUSAGE_POSITION, 0, 0 },
            { D3DDECLUSAGE_POSITION, 1, 1 },
            { D3DDECLUSAGE_POSITION, 2, 2 },
            { D3DDECLUSAGE_POSITION, 3, 3 },
            { D3DDECLUSAGE_NORMAL, 0, 4 },
            { D3DDECLUSAGE_NORMAL, 1, 5 },
            { D3DDECLUSAGE_NORMAL, 2, 6 },
            { D3DDECLUSAGE_NORMAL, 3, 7 },
            { D3DDECLUSAGE_TANGENT, 0, 8 },
            { D3DDECLUSAGE_TANGENT, 1, 9 },
            { D3DDECLUSAGE_TANGENT, 2, 10 },
            { D3DDECLUSAGE_TANGENT, 3, 11 },
            { D3DDECLUSAGE_BINORMAL, 0, 12 },
            { D3DDECLUSAGE_TEXCOORD, 0, 13 },
            { D3DDECLUSAGE_TEXCOORD, 1, 14 },
            { D3DDECLUSAGE_TEXCOORD, 2, 15 },
            { D3DDECLUSAGE_TEXCOORD, 3, 16 },
            { D3DDECLUSAGE_COLOR, 0, 17 },
            { D3DDECLUSAGE_BLENDINDICES, 0, 18 },
            { D3DDECLUSAGE_BLENDWEIGHT, 0, 19 },
            { D3DDECLUSAGE_TEXCOORD, 4, 20 },
            { D3DDECLUSAGE_TEXCOORD, 5, 21 },
            { D3DDECLUSAGE_TEXCOORD, 6, 22 },
            { D3DDECLUSAGE_TEXCOORD, 7, 23 },
            { D3DDECLUSAGE_COLOR, 1, 24 },
            { D3DDECLUSAGE_BINORMAL, 1, 25 },
            { D3DDECLUSAGE_BLENDINDICES, 1, 26 },
            { D3DDECLUSAGE_BLENDWEIGHT, 1, 27 },
        };

        vertexElement = vertexElements;
        while (vertexElement->stream != 0xFF && vertexElement->type != D3DDECLTYPE_UNUSED)
        {
            uint32_t resolvedLocation = ~0;
            for (auto& location : locations)
            {
                if (location.usage == vertexElement->usage && location.usageIndex == vertexElement->usageIndex)
                {
                    resolvedLocation = location.location;
                    break;
                }
            }

            if (resolvedLocation == ~0)
            {
                // Bound but not used by any guest shaders.
                ++vertexElement;
                continue;
            }

            auto& inputElement = inputElements.emplace_back();
            inputElement.semanticName = ConvertDeclUsage(vertexElement->usage);
            inputElement.semanticIndex = vertexElement->usageIndex;
            inputElement.location = resolvedLocation;
            inputElement.format = ConvertDeclType(vertexElement->type);
            inputElement.slotIndex = vertexElement->stream;
            inputElement.alignedByteOffset = vertexElement->offset;

            switch (vertexElement->usage)
            {
            case D3DDECLUSAGE_NORMAL:
                switch (vertexElement->type)
                {
                case D3DDECLTYPE_SHORT2:
                case D3DDECLTYPE_SHORT4:
                case D3DDECLTYPE_SHORT2N:
                case D3DDECLTYPE_SHORT4N:
                case D3DDECLTYPE_USHORT2N:
                case D3DDECLTYPE_USHORT4N:
                case D3DDECLTYPE_FLOAT16_2:
                case D3DDECLTYPE_FLOAT16_4:
                    vertexDeclaration->swappedNormals |= 1 << vertexElement->usageIndex;
                    break;
                }

                break;
            case D3DDECLUSAGE_BINORMAL:
                switch (vertexElement->type)
                {
                case D3DDECLTYPE_SHORT2:
                case D3DDECLTYPE_SHORT4:
                case D3DDECLTYPE_SHORT2N:
                case D3DDECLTYPE_SHORT4N:
                case D3DDECLTYPE_USHORT2N:
                case D3DDECLTYPE_USHORT4N:
                case D3DDECLTYPE_FLOAT16_2:
                case D3DDECLTYPE_FLOAT16_4:
                    vertexDeclaration->swappedBinormals |= 1 << vertexElement->usageIndex;
                    break;
                }

                break;
            case D3DDECLUSAGE_TANGENT:
                switch (vertexElement->type)
                {
                case D3DDECLTYPE_SHORT2:
                case D3DDECLTYPE_SHORT4:
                case D3DDECLTYPE_SHORT2N:
                case D3DDECLTYPE_SHORT4N:
                case D3DDECLTYPE_USHORT2N:
                case D3DDECLTYPE_USHORT4N:
                case D3DDECLTYPE_FLOAT16_2:
                case D3DDECLTYPE_FLOAT16_4:
                    vertexDeclaration->swappedTangents |= 1 << vertexElement->usageIndex;
                    break;
                }

                break;
            case D3DDECLUSAGE_BLENDWEIGHT:
                switch (vertexElement->type)
                {
                case D3DDECLTYPE_SHORT2:
                case D3DDECLTYPE_SHORT4:
                case D3DDECLTYPE_SHORT2N:
                case D3DDECLTYPE_SHORT4N:
                case D3DDECLTYPE_USHORT2N:
                case D3DDECLTYPE_USHORT4N:
                case D3DDECLTYPE_FLOAT16_2:
                case D3DDECLTYPE_FLOAT16_4:
                    vertexDeclaration->swappedBlendWeights |= 1 << vertexElement->usageIndex;
                    break;
                }

                break;

            case D3DDECLUSAGE_TEXCOORD:
                switch (vertexElement->type)
                {
                case D3DDECLTYPE_SHORT2:
                case D3DDECLTYPE_SHORT4:
                case D3DDECLTYPE_SHORT2N:
                case D3DDECLTYPE_SHORT4N:
                case D3DDECLTYPE_USHORT2N:
                case D3DDECLTYPE_USHORT4N:
                case D3DDECLTYPE_FLOAT16_2:
                case D3DDECLTYPE_FLOAT16_4:
                    vertexDeclaration->swappedTexcoords |= 1 << vertexElement->usageIndex;
                    break;
                }

                break;
            }

            vertexDeclaration->vertexStreams[vertexElement->stream] = true;

            ++vertexElement;
        }

        auto addInputElement = [&](uint32_t usage, uint32_t usageIndex)
            {
                uint32_t location = ~0;

                for (auto& alsoLocation : locations)
                {
                    if (alsoLocation.usage == usage && alsoLocation.usageIndex == usageIndex)
                    {
                        location = alsoLocation.location;
                        break;
                    }
                }

                assert(location != ~0);

                for (auto& inputElement : inputElements)
                {
                    if (inputElement.location == location)
                        return;
                }

                auto format = RenderFormat::R32_FLOAT;
                switch (usage)
                {
                case D3DDECLUSAGE_NORMAL:
                case D3DDECLUSAGE_TANGENT:
                case D3DDECLUSAGE_BINORMAL:
                case D3DDECLUSAGE_BLENDINDICES:
                    format = RenderFormat::R32G32B32_FLOAT;
                    break;
                }

                inputElements.emplace_back(ConvertDeclUsage(usage), usageIndex, location, format, 15, 0);
            };

        // Assign any unbound usages to null buffer slot.
        for (auto& location : locations)
        {
            addInputElement(location.usage, location.usageIndex);
        }

        vertexDeclaration->inputElements = std::make_unique<RenderInputElement[]>(inputElements.size());
        std::copy(inputElements.begin(), inputElements.end(), vertexDeclaration->inputElements.get());

        vertexDeclaration->vertexElements = std::make_unique<GuestVertexElement[]>(vertexElementCount + 1);
        std::copy(vertexElements, vertexElements + vertexElementCount + 1, vertexDeclaration->vertexElements.get());

        vertexDeclaration->inputElementCount = uint32_t(inputElements.size());
        vertexDeclaration->vertexElementCount = vertexElementCount + 1;
    }

    vertexDeclaration->AddRef();
    return vertexDeclaration;
}

static GuestVertexDeclaration* CreateVertexDeclaration(GuestVertexElement* vertexElements)
{
    auto vertexDeclaration = CreateVertexDeclarationWithoutAddRef(vertexElements);
    vertexDeclaration->AddRef();
    return vertexDeclaration;
}

static void SetVertexDeclaration(GuestDevice* device, GuestVertexDeclaration* vertexDeclaration) 
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::SetVertexDeclaration;
    cmd.setVertexDeclaration.vertexDeclaration = vertexDeclaration;
    g_renderQueue.enqueue(cmd);

    device->vertexDeclaration = g_memory.MapVirtual(vertexDeclaration);
}

static void ProcSetVertexDeclaration(const RenderCommand& cmd)
{
    auto& args = cmd.setVertexDeclaration;

    if (args.vertexDeclaration != nullptr)
    {
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.swappedTexcoords, args.vertexDeclaration->swappedTexcoords);
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.swappedNormals, args.vertexDeclaration->swappedNormals);
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.swappedBinormals, args.vertexDeclaration->swappedBinormals);
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.swappedTangents, args.vertexDeclaration->swappedTangents);
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.swappedBlendWeights, args.vertexDeclaration->swappedBlendWeights);

        uint32_t specConstants = g_pipelineState.specConstants;
        if (args.vertexDeclaration->hasR11G11B10Normal)
            specConstants |= SPEC_CONSTANT_R11G11B10_NORMAL;
        else
            specConstants &= ~SPEC_CONSTANT_R11G11B10_NORMAL;

        SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.specConstants, specConstants);
    }
    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.vertexDeclaration, args.vertexDeclaration);
}

static ShaderCacheEntry* FindShaderCacheEntry(XXH64_hash_t hash)
{
    auto end = g_shaderCacheEntries + g_shaderCacheEntryCount;
    auto findResult = std::lower_bound(g_shaderCacheEntries, end, hash, [](ShaderCacheEntry& lhs, XXH64_hash_t rhs)
        {
            return lhs.hash < rhs;
        });

    return findResult != end && findResult->hash == hash ? findResult : nullptr;
}

// The one GuestShader of a cache entry, made on first use: by the game, or before it starts by
// PrecompileRecordedPipelines.
static GuestShader* GetGuestShader(ShaderCacheEntry* entry, ResourceType resourceType)
{
    if (entry->guestShader == nullptr)
    {
        auto shader = g_userHeap.AllocPhysical<GuestShader>(resourceType);

        if (entry->hash == 0x85ED723035ECF535)
            shader->shader = CREATE_SHADER(blend_color_alpha_ps);
        else if (entry->hash == 0xB1086A4947A797DE)
            shader->shader = CREATE_SHADER(csd_no_tex_vs);
        else if (entry->hash == 0xB4CAFC034A37C8A8)
            shader->shader = CREATE_SHADER(csd_vs);
        else
            shader->shaderCacheEntry = entry;

        entry->guestShader = shader;
    }
    return entry->guestShader;
}

static GuestShader* CreateShader(const be<uint32_t>* function, ResourceType resourceType)
{
    XXH64_hash_t hash = XXH3_64bits(function, function[1] + function[2]);

    static uint32_t s_createVsCount = 0;
    static uint32_t s_createPsCount = 0;
    if (resourceType == ResourceType::VertexShader)
        ++s_createVsCount;
    else if (resourceType == ResourceType::PixelShader)
        ++s_createPsCount;

    const uint32_t callIndex = (resourceType == ResourceType::VertexShader) ? s_createVsCount : s_createPsCount;
    if (callIndex <= 25 || (callIndex % 500) == 0)
    {
        LOGF_WARNING("CreateShader {} #{} funcPtr=0x{:X} byteSize={} hash=0x{:X}",
            (resourceType == ResourceType::VertexShader) ? "VS" : "PS",
            callIndex,
            reinterpret_cast<uintptr_t>(function),
            ByteSwap(function[1].value) + ByteSwap(function[2].value),
            hash);
    }

    if (g_shaderCacheEntryCount == 0)
    {
        LOG_ERROR("Shader cache is empty (g_shaderCacheEntryCount == 0). GTA IV shader extraction/recompilation has not been implemented yet.");
        LOG_ERROR("Expected: build with tools/build/build.sh, which recompiles the shaders from your common.rpf into build/generated/shader_cache.cpp.");
        os::file_writer::Flush();
        std::_Exit(1);
    }

    auto findResult = FindShaderCacheEntry(hash);
    GuestShader* shader = nullptr;

    if (callIndex <= 25 || (callIndex % 500) == 0)
    {
        LOGF_WARNING("CreateShader {} #{} cacheLookup={}",
            (resourceType == ResourceType::VertexShader) ? "VS" : "PS",
            callIndex,
            (findResult != nullptr) ? "HIT" : "MISS");
    }

    if (findResult == nullptr) {
        LOGF_ERROR("Shader of function {:x} is not found by value: {:x}", reinterpret_cast<uintptr_t>(function), hash);
        LOG_ERROR("This usually means the shader cache is incomplete for this title.");
        os::file_writer::Flush();
        std::_Exit(1);
    }
    if (findResult != nullptr)
        shader = GetGuestShader(findResult, resourceType);

    if (shader == nullptr)
        shader = g_userHeap.AllocPhysical<GuestShader>(resourceType);
    else
        shader->AddRef();

    if (hash == 0x31173204A896098A)
        g_csdShader = shader;

    return shader;
}

// Runs before the guest thread starts (main.cpp): rebuilds the recorded pipelines' shaders and
// vertex declarations here, then compiles the pipelines on worker threads. The objects get an extra
// reference, so the game never frees them and the pointers (part of the pipeline hash) stay valid.
// Every driver measured so far is slow to compile at the first draw (docs/engine-notes.md, "On every
// GPU"); compiling here costs seconds once and about 0.1 s at later starts.
static bool WantShaderLibraries()
{
    return Debug::Get("NO_SHADER_PRECOMPILE") == nullptr && g_capabilities.graphicsPipelineLibraryFastLinking;
}

static bool WantBlockingRecordedCompile()
{
    if (Debug::Get("NO_SHADER_PRECOMPILE") != nullptr || Debug::Get("NO_PIPELINE_PRECOMPILE") != nullptr)
        return false;
    return g_device->getDescription().vendor == RenderDeviceVendor::NVIDIA;
}

static std::filesystem::path PipelineCachePath()
{
    return GetUserPath() / "pipeline_cache.bin";
}

static void LoadPipelineCache()
{
    std::ifstream file(PipelineCachePath(), std::ios::binary);
    if (!file)
        return;
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (!data.empty())
        g_device->loadPipelineCache(data.data(), data.size());
}

static void SavePipelineCache()
{
    const size_t size = g_device->copyPipelineCache(nullptr, 0);
    if (size == 0)
        return;
    std::vector<uint8_t> data(size);
    const size_t written = g_device->copyPipelineCache(data.data(), data.size());
    if (written == 0 || written > data.size())
        return;
    data.resize(written);
    std::ofstream file(PipelineCachePath(), std::ios::binary | std::ios::trunc);
    if (file)
        file.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
}

static void FinishCompileProgress()
{
    if (g_commandListStates[0])
    {
        g_queue->waitForCommandFence(g_commandFences[0].get());
        g_commandListStates[0] = false;
    }
    if (g_presentSerial > 0)
        WaitForPresents(g_presentSerial);
    g_uploadAllocators[0].reset();
    g_frame = 0;
}

// In the look of the launcher and PC settings, the bar in the colour of the game that starts.
static void DrawCompileProgress(const char* label, uint32_t done, uint32_t total)
{
    using MenuKit::Color;
    constexpr float kBarWidth = 0.375f, kBarHeight = 10.0f; // the width as a part of the screen's
    constexpr float kTextSize = 36.0f, kTextAbove = 40.0f;
    const auto canvas = MenuKit::Canvas::Make(ImGui::GetBackgroundDrawList(), ImGui::GetIO().DisplaySize, 1.0f,
        std::clamp(float(Config::MenuScale), 0.5f, 2.0f));
    const auto text = [&](uint32_t count) { return fmt::format("{}: {}/{}", label, count, total); };
    // Large menus: the bar is never shorter than the text.
    const float width = std::max(canvas.width * kBarWidth, canvas.TextWidth(text(total), kTextSize));
    MenuKit::Rect bar{ (canvas.width - width) * 0.5f, (canvas.height - kBarHeight) * 0.5f, width, kBarHeight };
    canvas.Text(bar.x, bar.y - kTextAbove, text(done), kTextSize, Color(0xFFFFFF));
    canvas.Bar(bar, Color(0x3A3A3A));
    if (done == 0 || total == 0)
        return;
    bar.w *= std::min(1.0f, float(done) / float(total));
    canvas.Bar(bar, Color(PlayedGame::Of(g_game.id, App::s_episode).accent));
}

static void PresentCompileProgress(const char* label, uint32_t done, uint32_t total)
{
    static auto s_last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    const bool finished = total > 0 && done >= total;
    if (!finished && now - s_last < std::chrono::milliseconds(100))
        return;
    s_last = now;

    SDL_PumpEvents();
    if (g_swapChain == nullptr || g_backBuffer == nullptr)
        return;

    // The frame's own list is open since CreateHostDevice, with the barriers of the null textures in
    // it, and the game's first frame goes on recording there. This screen must not touch it: recording
    // into a list that was submitted crashed NVIDIA's driver (issue #27; RADV let it pass). The blit
    // list stands in for it until the return, for WaitForGPU in a swap chain resize too.
    struct ProgressList
    {
        ProgressList() { std::swap(g_commandLists[0], g_presentCommandLists[0]); }
        ~ProgressList() { std::swap(g_commandLists[0], g_presentCommandLists[0]); }
    } progressList;

    if (Video::s_viewportWidth == 0)
        Video::ComputeViewportDimensions();
    if (g_commandListStates[0])
    {
        g_queue->waitForCommandFence(g_commandFences[0].get());
        g_commandListStates[0] = false;
    }
    g_frame = 0;
    g_uploadAllocators[0].reset();
    CheckSwapChain();
    if (!g_swapChainValid)
        return;

    ImGui_ImplSDL3_NewFrame();
    ImGui::GetIO().DisplaySize = ImVec2(float(g_swapChain->getWidth()), float(g_swapChain->getHeight()));
    ImGui::NewFrame();
    DrawCompileProgress(label, done, total);
    ImGui::Render();

    auto* swapChainTexture = g_swapChain->getTexture(g_backBufferIndex);
    auto& framebuffer = g_backBuffer->framebuffers[swapChainTexture];
    if (!framebuffer)
    {
        RenderFramebufferDesc fbDesc;
        fbDesc.colorAttachments = const_cast<const RenderTexture**>(&swapChainTexture);
        fbDesc.colorAttachmentsCount = 1;
        framebuffer = g_device->createFramebuffer(fbDesc);
    }

    auto& commandList = g_commandLists[0];
    commandList->begin();
    commandList->barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(swapChainTexture, RenderTextureLayout::COLOR_WRITE));
    commandList->setFramebuffer(framebuffer.get());
    commandList->clearColor(0, RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
    if (ImGui::GetDrawData() != nullptr && ImGui::GetDrawData()->CmdListsCount != 0)
        RecordImGui(0, 0);
    commandList->barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(swapChainTexture, RenderTextureLayout::PRESENT));
    commandList->end();

    const RenderCommandList* lists[] = { commandList.get() };
    RenderCommandSemaphore* waits[] = { g_acquireSemaphores[0].get() };
    RenderCommandSemaphore* signals[] = { g_renderSemaphores[g_presentSlot].get() };
    g_queue->executeCommandLists(lists, 1, waits, 1, signals, 1, g_commandFences[0].get());
    g_commandListStates[0] = true;
    if (UsePresentThread())
    {
        SignalPresentFence(g_presentFences[g_presentSlot].get());
        QueuePresent(g_backBufferIndex, g_presentSlot, true);
    }
    else
    {
        g_swapChainValid = PresentFrame(g_backBufferIndex, g_presentSlot);
    }
    g_presentSlot = (g_presentSlot + 1) % NUM_PRESENT_SLOTS;
    if (g_presentSerial > MAX_QUEUED_PRESENTS)
        WaitForPresents(g_presentSerial - MAX_QUEUED_PRESENTS);
}

struct ShaderLibraryKey
{
    uint64_t shader = 0;
    uint32_t specConstants = 0;
    uint32_t sampleCount = 0;
    uint32_t flags = 0;
    bool operator==(const ShaderLibraryKey& other) const
    {
        return shader == other.shader && specConstants == other.specConstants && sampleCount == other.sampleCount && flags == other.flags;
    }
};

struct ShaderLibraryKeyHash
{
    size_t operator()(const ShaderLibraryKey& key) const noexcept
    {
        return size_t(XXH3_64bits(&key, sizeof(key)));
    }
};

static std::mutex g_shaderLibraryMutex;
static std::unordered_map<ShaderLibraryKey, std::unique_ptr<RenderPipeline>, ShaderLibraryKeyHash> g_shaderLibraries;

template<typename Create>
static RenderPipeline* GetShaderLibrary(const ShaderLibraryKey& key, Create&& create)
{
    {
        std::lock_guard lock(g_shaderLibraryMutex);
        const auto found = g_shaderLibraries.find(key);
        if (found != g_shaderLibraries.end())
            return found->second.get();
    }
    auto created = create();
    std::lock_guard lock(g_shaderLibraryMutex);
    auto& slot = g_shaderLibraries[key];
    if (slot == nullptr)
        slot = std::move(created);
    return slot.get();
}

static ShaderLibraryKey MakeLibraryKey(const void* shader, uint32_t specConstants, uint32_t sampleCount, uint32_t flags)
{
    ShaderLibraryKey key{};
    key.shader = reinterpret_cast<uintptr_t>(shader);
    key.specConstants = specConstants;
    key.sampleCount = sampleCount;
    key.flags = flags;
    return key;
}

static std::unique_ptr<RenderPipeline> MakeStageLibrary(const RenderShader* shader, uint32_t specConstants, uint32_t sampleCount, bool depthClamp, bool alphaToCoverage, uint32_t libraryFlags)
{
    RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = g_pipelineLayout.get();
    if (libraryFlags == RenderGraphicsLibraryFlag::PRE_RASTERIZATION)
        desc.vertexShader = shader;
    else
        desc.pixelShader = shader;
    desc.depthClipEnabled = !depthClamp;
    desc.dynamicDepthBiasEnabled = true;
    desc.multisampling.sampleCount = sampleCount != 0 ? sampleCount : uint32_t(RenderSampleCount::COUNT_1);
    desc.alphaToCoverageEnabled = alphaToCoverage;
    RenderSpecConstant specConstant;
    specConstant.value = specConstants;
    if (specConstants != 0)
    {
        desc.specConstants = &specConstant;
        desc.specConstantsCount = 1;
    }
    return g_device->createGraphicsPipelineLibrary(desc, libraryFlags);
}

static ShaderLibraryKey VertexInputKey(const RenderGraphicsPipelineDesc& desc)
{
    std::vector<uint32_t> words;
    words.push_back(uint32_t(desc.primitiveTopology));
    words.push_back(desc.inputElementsCount);
    for (uint32_t i = 0; i < desc.inputElementsCount; i++)
    {
        const auto& element = desc.inputElements[i];
        words.push_back(element.location);
        words.push_back(uint32_t(element.format));
        words.push_back(element.slotIndex);
        words.push_back(element.alignedByteOffset);
    }
    words.push_back(desc.inputSlotsCount);
    for (uint32_t i = 0; i < desc.inputSlotsCount; i++)
    {
        words.push_back(desc.inputSlots[i].index);
        words.push_back(desc.inputSlots[i].stride);
    }
    const uint64_t hash = XXH3_64bits(words.data(), words.size() * sizeof(uint32_t));
    return MakeLibraryKey(reinterpret_cast<void*>(hash), 0, 0, 0x10u);
}

static ShaderLibraryKey FragmentOutputKey(const RenderGraphicsPipelineDesc& desc)
{
    std::vector<uint32_t> words;
    words.push_back(desc.renderTargetCount);
    words.push_back(uint32_t(desc.depthTargetFormat));
    words.push_back(uint32_t(desc.multisampling.sampleCount));
    words.push_back(desc.alphaToCoverageEnabled ? 1u : 0u);
    for (uint32_t i = 0; i < desc.renderTargetCount; i++)
    {
        const auto& blend = desc.renderTargetBlend[i];
        words.push_back(uint32_t(desc.renderTargetFormat[i]));
        words.push_back(blend.blendEnabled ? 1u : 0u);
        words.push_back(uint32_t(blend.srcBlend));
        words.push_back(uint32_t(blend.dstBlend));
        words.push_back(uint32_t(blend.blendOp));
        words.push_back(uint32_t(blend.srcBlendAlpha));
        words.push_back(uint32_t(blend.dstBlendAlpha));
        words.push_back(uint32_t(blend.blendOpAlpha));
        words.push_back(blend.renderTargetWriteMask);
    }
    const uint64_t hash = XXH3_64bits(words.data(), words.size() * sizeof(uint32_t));
    return MakeLibraryKey(reinterpret_cast<void*>(hash), 0, 0, 0x20u);
}

// The spec constants a shader reads. Its cache entry's mask also carries traits (SHADER_TRAIT_*),
// which are facts about the shader and never set as spec constants.
static uint32_t SpecConstantBits(const GuestShader* shader)
{
    return shader != nullptr && shader->shaderCacheEntry != nullptr ? shader->shaderCacheEntry->specConstantsMask & ~SHADER_TRAIT_MASK : 0;
}

static std::unique_ptr<RenderPipeline> LinkShaderLibraries(const RenderGraphicsPipelineDesc& desc, uint32_t vsSpecBits, uint32_t psSpecBits)
{
    const uint32_t specConstants = desc.specConstantsCount > 0 && desc.specConstants != nullptr ? desc.specConstants[0].value : 0;
    const bool depthClamp = !desc.depthClipEnabled;
    const uint32_t sampleCount = desc.multisampling.sampleCount != 0 ? desc.multisampling.sampleCount : uint32_t(RenderSampleCount::COUNT_1);
    // Each stage is keyed by the bits it reads: with the pixel shader's bits in the vertex shader's
    // key, the vertex library compiled up front was not found and compiled again at the draw.
    const uint32_t vsSpec = specConstants & vsSpecBits;
    const uint32_t psSpec = specConstants & psSpecBits;

    RenderPipeline* vertexInput = GetShaderLibrary(VertexInputKey(desc), [&] {
        return g_device->createGraphicsPipelineLibrary(desc, RenderGraphicsLibraryFlag::VERTEX_INPUT);
    });
    RenderPipeline* preRaster = GetShaderLibrary(MakeLibraryKey(desc.vertexShader, vsSpec, 1, depthClamp ? 1u : 0u), [&] {
        return MakeStageLibrary(desc.vertexShader, vsSpec, 1, depthClamp, false, RenderGraphicsLibraryFlag::PRE_RASTERIZATION);
    });
    RenderPipeline* fragment = GetShaderLibrary(MakeLibraryKey(desc.pixelShader, psSpec, sampleCount, desc.alphaToCoverageEnabled ? 2u : 0u), [&] {
        return MakeStageLibrary(desc.pixelShader, psSpec, sampleCount, false, desc.alphaToCoverageEnabled, RenderGraphicsLibraryFlag::FRAGMENT_SHADER);
    });
    RenderPipeline* fragmentOutput = GetShaderLibrary(FragmentOutputKey(desc), [&] {
        return g_device->createGraphicsPipelineLibrary(desc, RenderGraphicsLibraryFlag::FRAGMENT_OUTPUT);
    });
    if (vertexInput == nullptr || preRaster == nullptr || fragment == nullptr || fragmentOutput == nullptr)
        return nullptr;
    const RenderPipeline* libraries[] = { vertexInput, preRaster, fragment, fragmentOutput };
    return g_device->linkGraphicsPipelines(desc, libraries, std::size(libraries));
}

static int SpirvExecutionModel(const uint8_t* code, size_t size)
{
    if (code == nullptr || size < 20)
        return -1;
    const auto* words = reinterpret_cast<const uint32_t*>(code);
    if (words[0] != 0x07230203u)
        return -1;
    const size_t count = size / 4;
    for (size_t i = 5; i < count; )
    {
        const uint32_t wordCount = words[i] >> 16;
        const uint32_t op = words[i] & 0xFFFFu;
        if (wordCount == 0 || i + wordCount > count)
            break;
        if (op == 15 && wordCount >= 2) // OpEntryPoint, then the execution model
            return int(words[i + 1]);
        i += wordCount;
    }
    return -1;
}

// The spec constant values the game's draws use with a shader that reads these bits: alpha test on or
// off, and render target 0 in the 7e3 float format without or with blending (never both bits).
// Recorded sessions have no others; the float bits of targets 1-3 would multiply the count by up to
// 64, and a draw that does need one compiles it then.
static void SpecConstantVariants(uint32_t bits, std::vector<uint32_t>& out)
{
    out.clear();
    for (uint32_t alpha : { 0u, uint32_t(SPEC_CONSTANT_ALPHA_TEST) })
    {
        for (uint32_t target : { 0u, uint32_t(SPEC_CONSTANT_UNSIGNED_FLOAT_RT0), uint32_t(SPEC_CONSTANT_UNSIGNED_FLOAT_BLEND_RT0) })
        {
            if (((alpha | target) & ~bits) == 0)
                out.push_back(alpha | target);
        }
    }
}

struct ShaderLibraryJob
{
    const RenderShader* shader = nullptr;
    uint32_t specConstants = 0;
    bool depthClamp = false;
    bool fragment = false;
};

static void CompileShaderLibraries()
{
    if (g_shaderCache == nullptr || g_shaderCacheEntryCount == 0)
        return;

    std::vector<ShaderLibraryJob> jobs;
    std::vector<uint32_t> variants;
    uint32_t skipped = 0;
    for (size_t i = 0; i < g_shaderCacheEntryCount; i++)
    {
        ShaderCacheEntry* entry = &g_shaderCacheEntries[i];
        const uint8_t* compressed = g_shaderCache.get() + entry->spirvOffset;
        std::vector<uint8_t> decoded(smolv::GetDecodedBufferSize(compressed, entry->spirvSize));
        if (!smolv::Decode(compressed, entry->spirvSize, decoded.data(), decoded.size()))
        {
            skipped++;
            continue;
        }
        const int model = SpirvExecutionModel(decoded.data(), decoded.size());
        if (model != 0 && model != 4)
        {
            skipped++;
            continue;
        }
        const bool fragment = model == 4;
        GuestShader* guest = GetGuestShader(entry, fragment ? ResourceType::PixelShader : ResourceType::VertexShader);
        if (GetOrLinkShader(guest, 0) == nullptr)
        {
            skipped++;
            continue;
        }
        SpecConstantVariants(SpecConstantBits(guest), variants);
        if (fragment)
        {
            for (uint32_t spec : variants)
                jobs.push_back(ShaderLibraryJob{ guest->shader.get(), spec, false, true });
        }
        else
        {
            for (uint32_t spec : variants)
            {
                jobs.push_back(ShaderLibraryJob{ guest->shader.get(), spec, false, false });
                jobs.push_back(ShaderLibraryJob{ guest->shader.get(), spec, true, false });
            }
        }
    }
    jobs.push_back(ShaderLibraryJob{ nullptr, 0, false, true });

    const uint32_t total = uint32_t(jobs.size());
    const uint32_t threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u);
    LOGF_IMPL(Utility, "Video", "compiling {} shader libraries on {} threads ({} shaders skipped)", total, threads, skipped);
    const auto start = std::chrono::steady_clock::now();
    std::atomic<uint32_t> next{ 0 };
    std::atomic<uint32_t> done{ 0 };
    std::atomic<uint32_t> running{ threads };
    for (uint32_t i = 0; i < threads; i++)
    {
        std::thread([&]
        {
            while (true)
            {
                const uint32_t index = next++;
                if (index >= total)
                    break;
                const ShaderLibraryJob& job = jobs[index];
                // Must match LinkShaderLibraries: fragment flags 0 (alpha-to-coverage is created on link),
                // vertex flags 1 when depth clamp is on.
                const uint32_t flags = job.fragment ? 0u : (job.depthClamp ? 1u : 0u);
                // The host surfaces are all single-sampled (XenosBridge::CreateHostSurface).
                constexpr uint32_t samples = uint32_t(RenderSampleCount::COUNT_1);
                const ShaderLibraryKey key = MakeLibraryKey(job.shader, job.specConstants, samples, flags);
                const uint32_t libraryFlags = job.fragment ? RenderGraphicsLibraryFlag::FRAGMENT_SHADER : RenderGraphicsLibraryFlag::PRE_RASTERIZATION;
                GetShaderLibrary(key, [&] {
                    return MakeStageLibrary(job.shader, job.specConstants, samples, job.depthClamp, false, libraryFlags);
                });
                done++;
            }
            running--;
        }).detach();
    }
    while (running.load() != 0)
    {
        PresentCompileProgress("Compiling shaders", done.load(), total);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    PresentCompileProgress("Compiling shaders", total, total);
    LOGF_IMPL(Utility, "Video", "compiled {} shader libraries in {:.0f} ms", total,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

static bool g_recordedParsed = false;

static void StartRecordedPipelineWorkers();

static void PrecompileRecordedPipelines(bool startWorkers)
{
    if (g_recordedParsed)
    {
        if (startWorkers)
            StartRecordedPipelineWorkers();
        return;
    }
    g_recordedParsed = true;

    if (Debug::Get("NO_PIPELINE_PRECOMPILE") != nullptr)
        return;

    const auto path = GetPipelineFilePath();
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return;
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    file.close();

    const PipelineFileHeader expected;
    if (data.size() < sizeof(expected) || memcmp(data.data(), &expected, sizeof(expected)) != 0)
    {
        LOGF_IMPL(Utility, "Video", "{}: not from this build, starting over", path.string());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return;
    }

    size_t offset = sizeof(expected), skipped = 0;
    std::vector<GuestVertexElement> elements;
    while (offset < data.size())
    {
        uint64_t vsHash, psHash;
        uint32_t elementCount;
        const size_t fixed = sizeof(vsHash) + sizeof(psHash) + sizeof(elementCount);
        if (data.size() - offset < fixed)
            break;
        memcpy(&vsHash, &data[offset], sizeof(vsHash));
        memcpy(&psHash, &data[offset + 8], sizeof(psHash));
        memcpy(&elementCount, &data[offset + 16], sizeof(elementCount));
        if (elementCount == 0 || elementCount > kMaxRecordedElements ||
            data.size() - offset - fixed < elementCount * sizeof(GuestVertexElement) + sizeof(PipelineState))
        {
            break; // torn by a crash while writing
        }
        const uint8_t* record = &data[offset];
        const size_t recordSize = fixed + elementCount * sizeof(GuestVertexElement) + sizeof(PipelineState);
        offset += recordSize;
        g_recordedPipelines.insert(XXH3_64bits(record, recordSize));

        ShaderCacheEntry* vsEntry = FindShaderCacheEntry(vsHash);
        ShaderCacheEntry* psEntry = psHash != 0 ? FindShaderCacheEntry(psHash) : nullptr;
        if (vsEntry == nullptr || (psHash != 0 && psEntry == nullptr))
        {
            skipped++;
            continue;
        }

        PrecompiledPipeline entry;
        memcpy(&entry.state, record + fixed + elementCount * sizeof(GuestVertexElement), sizeof(PipelineState));
        entry.state.vertexShader = GetGuestShader(vsEntry, ResourceType::VertexShader);
        entry.state.vertexShader->AddRef();
        if (psEntry != nullptr)
        {
            entry.state.pixelShader = GetGuestShader(psEntry, ResourceType::PixelShader);
            entry.state.pixelShader->AddRef();
        }
        elements.resize(elementCount);
        memcpy(elements.data(), record + fixed, elementCount * sizeof(GuestVertexElement));
        elements.back().stream = 0xFF; // D3DDECL_END, whatever the file says
        elements.back().type = D3DDECLTYPE_UNUSED;
        entry.state.vertexDeclaration = CreateVertexDeclarationWithoutAddRef(elements.data()); // adds a reference
        // The render thread hashes the sanitized state. With shader libraries that also canonicalizes
        // the dynamic depth, stencil and cull fields, so the recorded pipeline is the one it will look up.
        if (g_useShaderLibraries)
            SanitizePipelineState(entry.state);

        entry.hash = XXH3_64bits(&entry.state, sizeof(entry.state));
        if (g_precompiledIndex.emplace(entry.hash, g_precompiled.size()).second)
            g_precompiled.push_back(std::move(entry));
    }

    if (offset != data.size())
    {
        // Cut off the torn record, so the next ones are appended after a whole one.
        std::error_code ec;
        std::filesystem::resize_file(path, offset, ec);
    }

    if (g_precompiled.empty())
        return;

    LOGF_IMPL(Utility, "Video", "recorded pipelines: {} ready, {} skipped (shaders not in this build)", g_precompiled.size(), skipped);

    if (startWorkers)
        StartRecordedPipelineWorkers();
}

static void StartRecordedPipelineWorkers()
{
    if (g_precompiled.empty() || g_recordedRunning.load() != 0)
        return;

    const uint32_t threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u);
    LOGF_IMPL(Utility, "Video", "precompiling {} recorded pipelines on {} threads", g_precompiled.size(), threads);

    g_recordedNext = 0;
    g_recordedCompiled = 0;
    g_recordedRunning = threads;
    const auto start = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < threads; i++)
    {
        std::thread([start]
        {
            while (true)
            {
                const size_t index = g_recordedNext++;
                if (index >= g_precompiled.size())
                    break;
                auto& entry = g_precompiled[index];
                {
                    std::lock_guard lock(g_precompileMutex);
                    if (entry.status != PrecompiledPipeline::Status::Queued)
                        continue; // the render thread needed it first and compiled it itself
                    entry.status = PrecompiledPipeline::Status::Compiling;
                }
                auto pipeline = CreateGraphicsPipeline(entry.state);
                {
                    std::lock_guard lock(g_precompileMutex);
                    entry.pipeline = std::move(pipeline);
                    entry.status = PrecompiledPipeline::Status::Done;
                }
                g_precompileDone.notify_all();
                g_recordedCompiled++;
            }
            if (--g_recordedRunning == 0)
            {
                LOGF_IMPL(Utility, "Video", "precompiled {} pipelines in {:.0f} ms", g_recordedCompiled.load(),
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
                SavePipelineCache();
            }
        }).detach();
    }
}

static void WaitForRecordedPipelines(const char* label)
{
    if (g_recordedRunning.load() == 0)
        return;
    const uint32_t total = uint32_t(g_precompiled.size());
    while (g_recordedRunning.load() != 0)
    {
        PresentCompileProgress(label, uint32_t(g_recordedCompiled.load()), total);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    PresentCompileProgress(label, total, total);
}

static GuestShader* CreateVertexShader(const be<uint32_t>* function) 
{
    return CreateShader(function, ResourceType::VertexShader);
}

static void SetVertexShader(GuestDevice* device, GuestShader* shader)
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::SetVertexShader;
    cmd.setVertexShader.shader = shader;
    g_renderQueue.enqueue(cmd);
}

static void ProcSetVertexShader(const RenderCommand& cmd)
{
    GuestShader* shader = cmd.setVertexShader.shader;

    if (shader != nullptr &&
    shader->shaderCacheEntry != nullptr)
    {
    }

    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.vertexShader, shader);
}

static void SetStreamSource(GuestDevice* device, uint32_t index, GuestBuffer* buffer, uint32_t offset, uint32_t stride) 
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::SetStreamSource;
    cmd.setStreamSource.index = index;
    cmd.setStreamSource.buffer = buffer;
    cmd.setStreamSource.offset = offset;
    cmd.setStreamSource.stride = stride;
    g_renderQueue.enqueue(cmd);
}

static void ProcSetStreamSource(const RenderCommand& cmd)
{
    const auto& args = cmd.setStreamSource;

    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.vertexStrides[args.index], uint8_t(args.buffer != nullptr ? args.stride : 0));

    bool dirty = false;

    SetDirtyValue(dirty, g_vertexBufferViews[args.index].buffer, args.buffer != nullptr ? args.buffer->buffer->at(args.offset) : RenderBufferReference{});
    SetDirtyValue(dirty, g_vertexBufferViews[args.index].size, args.buffer != nullptr ? (args.buffer->dataSize - args.offset) : 0u);
    SetDirtyValue(dirty, g_inputSlots[args.index].stride, args.buffer != nullptr ? args.stride : 0u);

    if (dirty)
    {
        g_dirtyStates.vertexStreamFirst = std::min<uint8_t>(g_dirtyStates.vertexStreamFirst, args.index);
        g_dirtyStates.vertexStreamLast = std::max<uint8_t>(g_dirtyStates.vertexStreamLast, args.index);
    }
}

static void SetIndices(GuestDevice* device, GuestBuffer* buffer) 
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::SetIndices;
    cmd.setIndices.buffer = buffer;
    g_renderQueue.enqueue(cmd);
}

static void ProcSetIndices(const RenderCommand& cmd)
{
    const auto& args = cmd.setIndices;

    SetDirtyValue(g_dirtyStates.indices, g_indexBufferView.buffer, args.buffer != nullptr ? args.buffer->buffer->at(0) : RenderBufferReference{});
    SetDirtyValue(g_dirtyStates.indices, g_indexBufferView.format, args.buffer != nullptr ? args.buffer->format : RenderFormat::R16_UINT);
    SetDirtyValue(g_dirtyStates.indices, g_indexBufferView.size, args.buffer != nullptr ? args.buffer->dataSize : 0u);
}

static GuestShader* CreatePixelShader(const be<uint32_t>* function)
{
    return CreateShader(function, ResourceType::PixelShader);
}

static void SetPixelShader(GuestDevice* device, GuestShader* shader)
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::SetPixelShader;
    cmd.setPixelShader.shader = shader;
    g_renderQueue.enqueue(cmd);
}

static void ProcSetPixelShader(const RenderCommand& cmd)
{
    GuestShader* shader = cmd.setPixelShader.shader;

    if (shader != nullptr &&
        shader->shaderCacheEntry != nullptr)
    {
    }

    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.pixelShader, shader);
}

static void BeginConditionalSurvey(GuestDevice* device, uint32_t index)
{
    assert(index < CONDITIONAL_SURVEY_MAX && "Invalid conditional survey index.");

    RenderCommand cmd;
    cmd.type = RenderCommandType::SetConditionalSurvey;
    cmd.setConditionalSurvey.enabled = true;
    cmd.setConditionalSurvey.index = index;
    g_renderQueue.enqueue(cmd);
}

static void EndConditionalSurvey(GuestDevice* device)
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::SetConditionalSurvey;
    cmd.setConditionalSurvey.enabled = false;
    cmd.setConditionalSurvey.index = 0;
    g_renderQueue.enqueue(cmd);
}

static void ProcSetConditionalSurvey(const RenderCommand& cmd)
{
    uint32_t specConstants = g_pipelineState.specConstants;
    if (cmd.setConditionalSurvey.enabled)
    {
        // Clear previous survey result first.
        auto uploadBuffer = g_device->createBuffer(RenderBufferDesc::UploadBuffer(sizeof(uint32_t)));
        memset(uploadBuffer->map(), 0, sizeof(uint32_t));
        uploadBuffer->unmap();

        auto& commandList = g_commandLists[g_frame];
        commandList->barriers(RenderBarrierStage::COPY, RenderBufferBarrier(g_conditionalSurveyBuffer.get(), RenderBufferAccess::WRITE));
        commandList->copyBufferRegion(g_conditionalSurveyBuffer->at(cmd.setConditionalSurvey.index * sizeof(uint32_t)), uploadBuffer->at(0), sizeof(uint32_t));
        commandList->barriers(RenderBarrierStage::GRAPHICS, RenderBufferBarrier(g_conditionalSurveyBuffer.get(), RenderBufferAccess::READ | RenderBufferAccess::WRITE));

        g_tempBuffers[g_frame].emplace_back(std::move(uploadBuffer));

        specConstants |= SPEC_CONSTANT_CONDITIONAL_SURVEY;
    }
    else
        specConstants &= ~SPEC_CONSTANT_CONDITIONAL_SURVEY;

    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.specConstants, specConstants);
    SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.conditionalSurveyIndex, cmd.setConditionalSurvey.index);
}

static void BeginConditionalRendering(GuestDevice* device, uint32_t index)
{
    assert(index < CONDITIONAL_SURVEY_MAX && "Invalid conditional rendering index.");

    RenderCommand cmd;
    cmd.type = RenderCommandType::SetConditionalRendering;
    cmd.setConditionalRendering.enabled = true;
    cmd.setConditionalRendering.index = index;
    g_renderQueue.enqueue(cmd);
}

static void EndConditionalRendering(GuestDevice* device)
{
    RenderCommand cmd;
    cmd.type = RenderCommandType::SetConditionalRendering;
    cmd.setConditionalRendering.enabled = false;
    cmd.setConditionalRendering.index = 0;
    g_renderQueue.enqueue(cmd);
}

static void ProcSetConditionalRendering(const RenderCommand& cmd)
{
    uint32_t specConstants = g_pipelineState.specConstants;
    if (cmd.setConditionalRendering.enabled)
        specConstants |= SPEC_CONSTANT_CONDITIONAL_RENDERING;
    else
        specConstants &= ~SPEC_CONSTANT_CONDITIONAL_RENDERING;

    SetDirtyValue(g_dirtyStates.pipelineState, g_pipelineState.specConstants, specConstants);
    SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.conditionalRenderingIndex, cmd.setConditionalRendering.index);
}

static void SetClipPlane(GuestDevice* device, uint32_t index, const be<float>* plane)
{
    if (index != 0)
        return;

    SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.clipPlane[0], plane[0].get());
    SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.clipPlane[1], plane[1].get());
    SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.clipPlane[2], plane[2].get());
    SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.clipPlane[3], plane[3].get());
}

static std::thread g_renderThread([]
    {
        CrashReport::InitThread();
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        GuestThread::SetThreadName(GetCurrentThreadId(), "Render Thread");
#endif

        RenderCommand commands[32];

        while (true)
        {
            size_t count = g_renderQueue.wait_dequeue_bulk(commands, std::size(commands));

            for (size_t i = 0; i < count; i++)
            {
                auto& cmd = commands[i];
                switch (cmd.type)
                {
                case RenderCommandType::SetRenderState:                    ProcSetRenderState(cmd); break;
                case RenderCommandType::DestructResource:                  ProcDestructResource(cmd); break;
                case RenderCommandType::UnlockTextureRect:                 ProcUnlockTextureRect(cmd); break;
                case RenderCommandType::UnlockBuffer16:                    ProcUnlockBuffer16(cmd); break;
                case RenderCommandType::UnlockBuffer32:                    ProcUnlockBuffer32(cmd); break;
                case RenderCommandType::DrawImGui:                         ProcDrawImGui(cmd); break;
                case RenderCommandType::ExecuteCommandList:                ProcExecuteCommandList(cmd); break;
                case RenderCommandType::BeginCommandList:                  ProcBeginCommandList(cmd); break;
                case RenderCommandType::StretchRect:                       ProcStretchRect(cmd); break;
                case RenderCommandType::SetRenderTarget:                   ProcSetRenderTarget(cmd); break;
                case RenderCommandType::SetDepthStencilSurface:            ProcSetDepthStencilSurface(cmd); break;
                case RenderCommandType::ExecutePendingStretchRectCommands: ProcExecutePendingStretchRectCommands(cmd); break;
                case RenderCommandType::Clear:                             ProcClear(cmd); break;
                case RenderCommandType::SetViewport:                       ProcSetViewport(cmd); break;
                case RenderCommandType::SetTexture:                        ProcSetTexture(cmd); break;
                case RenderCommandType::SetScissorRect:                    ProcSetScissorRect(cmd); break;
                case RenderCommandType::SetSamplerState:                   ProcSetSamplerState(cmd); break;
                case RenderCommandType::SetBooleans:                       ProcSetBooleans(cmd); break;
                case RenderCommandType::SetVertexShaderConstants:          ProcSetVertexShaderConstants(cmd); break;
                case RenderCommandType::SetPixelShaderConstants:           ProcSetPixelShaderConstants(cmd); break;
                case RenderCommandType::AddPipeline:                       ProcAddPipeline(cmd); break;
                case RenderCommandType::DrawPrimitive:                     ProcDrawPrimitive(cmd); break;
                case RenderCommandType::DrawIndexedPrimitive:              ProcDrawIndexedPrimitive(cmd); break;
                case RenderCommandType::DrawPrimitiveUP:                   ProcDrawPrimitiveUP(cmd); break;
                case RenderCommandType::XenosDraw:                         XenosBridge::ProcDraw(cmd); break;
                case RenderCommandType::XenosPresentSurface:               XenosBridge::ProcPresentSurface(cmd); break;
                case RenderCommandType::XenosUploadTexture:                XenosBridge::ProcUploadTexture(cmd); XenosBridge::PassBarrier(1); break;
                case RenderCommandType::XenosResolve:                      XenosBridge::ProcResolve(cmd); XenosBridge::PassBarrier(2); break;
                case RenderCommandType::XenosClear:                        XenosBridge::ProcClear(cmd); XenosBridge::PassBarrier(4); break;
                case RenderCommandType::XenosColorToDepth:                 XenosBridge::ProcColorToDepth(cmd); XenosBridge::PassBarrier(8); break;
                case RenderCommandType::XenosDepthToColor:                 XenosBridge::ProcDepthToColor(cmd); XenosBridge::PassBarrier(16); break;
                case RenderCommandType::XenosEdgeCodes:                    XenosBridge::ProcEdgeCodes(cmd); break;
                case RenderCommandType::XenosTaa:                         XenosBridge::ProcTaa(cmd); break;
                case RenderCommandType::XenosRestoreDepth:                 XenosBridge::ProcRestoreDepth(cmd); XenosBridge::PassBarrier(32); break;
                case RenderCommandType::XenosCopyRegion:                   XenosBridge::ProcCopyRegion(cmd); XenosBridge::PassBarrier(64); break;
                case RenderCommandType::XenosUploadBuffer:                 XenosBridge::ProcUploadBuffer(cmd); break;
                case RenderCommandType::XenosReleaseBuffer:                XenosBridge::ProcReleaseBuffer(cmd); break;
                case RenderCommandType::XenosRescale:                      XenosBridge::ProcRescale(cmd); break;
                case RenderCommandType::SetVertexDeclaration:              ProcSetVertexDeclaration(cmd); break;
                case RenderCommandType::SetVertexShader:                   ProcSetVertexShader(cmd); break;
                case RenderCommandType::SetStreamSource:                   ProcSetStreamSource(cmd); break;
                case RenderCommandType::SetIndices:                        ProcSetIndices(cmd); break;
                case RenderCommandType::SetPixelShader:                    ProcSetPixelShader(cmd); break;
                case RenderCommandType::SetConditionalSurvey:              ProcSetConditionalSurvey(cmd); break;
                case RenderCommandType::SetConditionalRendering:           ProcSetConditionalRendering(cmd); break;
                default:                                                   assert(false && "Unrecognized render command type."); break;
                }
            }
        }
    });

struct GuestPictureData
{
    be<uint32_t> vtable;
    uint8_t flags;
    be<uint32_t> name;
    be<uint32_t> texture;
    be<uint32_t> type;
};

union Bxty {
    char _Buf[16];
    xpointer<uint32_t> _Ptr;
};

struct BEString
{
    char alval[1];
    Bxty bx;
    be<uint32_t> size;
    uint32_t res;

    const char* c_str() {
        uint32_t len = size.get();
        if (len == 0) {
            return alval;
        } else if (len < 16) {
            return bx._Buf;
        } else {
            return reinterpret_cast<const char*>(bx._Ptr.get());
        }
    }
};

struct GuestMyTexture
{
    be<uint32_t> vtable; // 0x0
    be<uint32_t> field0x4; // 0x4
    be<uint32_t> regIndex; // 0x8
    BEString str1; // 0xC
    BEString str2; // 0x28
    BEString str3; // 0x44
    be<uint32_t> byte60; // 0x60
    be<uint32_t> texture; // 0x64
    be<uint32_t> Surface[6]; // 0x64
    be<uint32_t> width; // 0x80
    be<uint32_t> height; // 0x84
    be<uint32_t> graphicsDevice; // 0x88
    be<uint32_t> guestDevice; // 0x8C
};

static RenderTextureDimension ConvertTextureDimension(ddspp::TextureType type)
{
    switch (type) 
    {
    case ddspp::Texture1D:
        return RenderTextureDimension::TEXTURE_1D;
    case ddspp::Texture2D:
    case ddspp::Cubemap:
        return RenderTextureDimension::TEXTURE_2D;
    case ddspp::Texture3D:
        return RenderTextureDimension::TEXTURE_3D;
    default:
        assert(false && "Unknown texture type from DDS.");
        return RenderTextureDimension::UNKNOWN;
    }
}

static RenderTextureViewDimension ConvertTextureViewDimension(ddspp::TextureType type)
{
    switch (type)
    {
    case ddspp::Texture1D:
        return RenderTextureViewDimension::TEXTURE_1D;
    case ddspp::Texture2D:
        return RenderTextureViewDimension::TEXTURE_2D;
    case ddspp::Texture3D:
        return RenderTextureViewDimension::TEXTURE_3D;
    case ddspp::Cubemap:
        return RenderTextureViewDimension::TEXTURE_CUBE;
    default:
        assert(false && "Unknown texture type from DDS.");
        return RenderTextureViewDimension::UNKNOWN;
    }
}

static RenderFormat ConvertDXGIFormat(ddspp::DXGIFormat format) 
{
    switch (format)
    {
    case ddspp::R32G32B32A32_TYPELESS:
        return RenderFormat::R32G32B32A32_TYPELESS;
    case ddspp::R32G32B32A32_FLOAT:
        return RenderFormat::R32G32B32A32_FLOAT;
    case ddspp::R32G32B32A32_UINT:
        return RenderFormat::R32G32B32A32_UINT;
    case ddspp::R32G32B32A32_SINT:
        return RenderFormat::R32G32B32A32_SINT;
    case ddspp::R32G32B32_TYPELESS:
        return RenderFormat::R32G32B32_TYPELESS;
    case ddspp::R32G32B32_FLOAT:
        return RenderFormat::R32G32B32_FLOAT;
    case ddspp::R32G32B32_UINT:
        return RenderFormat::R32G32B32_UINT;
    case ddspp::R32G32B32_SINT:
        return RenderFormat::R32G32B32_SINT;
    case ddspp::R16G16B16A16_TYPELESS:
        return RenderFormat::R16G16B16A16_TYPELESS;
    case ddspp::R16G16B16A16_FLOAT:
        return RenderFormat::R16G16B16A16_FLOAT;
    case ddspp::R16G16B16A16_UNORM:
        return RenderFormat::R16G16B16A16_UNORM;
    case ddspp::R16G16B16A16_UINT:
        return RenderFormat::R16G16B16A16_UINT;
    case ddspp::R16G16B16A16_SNORM:
        return RenderFormat::R16G16B16A16_SNORM;
    case ddspp::R16G16B16A16_SINT:
        return RenderFormat::R16G16B16A16_SINT;
    case ddspp::R32G32_TYPELESS:
        return RenderFormat::R32G32_TYPELESS;
    case ddspp::R32G32_FLOAT:
        return RenderFormat::R32G32_FLOAT;
    case ddspp::R32G32_UINT:
        return RenderFormat::R32G32_UINT;
    case ddspp::R32G32_SINT:
        return RenderFormat::R32G32_SINT;
    case ddspp::R8G8B8A8_TYPELESS:
        return RenderFormat::R8G8B8A8_TYPELESS;
    case ddspp::R8G8B8A8_UNORM:
        return RenderFormat::R8G8B8A8_UNORM;
    case ddspp::R8G8B8A8_UINT:
        return RenderFormat::R8G8B8A8_UINT;
    case ddspp::R8G8B8A8_SNORM:
        return RenderFormat::R8G8B8A8_SNORM;
    case ddspp::R8G8B8A8_SINT:
        return RenderFormat::R8G8B8A8_SINT;
    case ddspp::B8G8R8A8_UNORM:
        return RenderFormat::B8G8R8A8_UNORM;
    case ddspp::B8G8R8X8_UNORM:
        return RenderFormat::B8G8R8A8_UNORM;   
    case ddspp::R16G16_TYPELESS:
        return RenderFormat::R16G16_TYPELESS;
    case ddspp::R16G16_FLOAT:
        return RenderFormat::R16G16_FLOAT;
    case ddspp::R16G16_UNORM:
        return RenderFormat::R16G16_UNORM;
    case ddspp::R16G16_UINT:
        return RenderFormat::R16G16_UINT;
    case ddspp::R16G16_SNORM:
        return RenderFormat::R16G16_SNORM;
    case ddspp::R16G16_SINT:
        return RenderFormat::R16G16_SINT;
    case ddspp::R32_TYPELESS:
        return RenderFormat::R32_TYPELESS;
    case ddspp::D32_FLOAT:
        return RenderFormat::D32_FLOAT;
    case ddspp::R32_FLOAT:
        return RenderFormat::R32_FLOAT;
    case ddspp::R32_UINT:
        return RenderFormat::R32_UINT;
    case ddspp::R32_SINT:
        return RenderFormat::R32_SINT;
    case ddspp::R8G8_TYPELESS:
        return RenderFormat::R8G8_TYPELESS;
    case ddspp::R8G8_UNORM:
        return RenderFormat::R8G8_UNORM;
    case ddspp::R8G8_UINT:
        return RenderFormat::R8G8_UINT;
    case ddspp::R8G8_SNORM:
        return RenderFormat::R8G8_SNORM;
    case ddspp::R8G8_SINT:
        return RenderFormat::R8G8_SINT;
    case ddspp::R16_TYPELESS:
        return RenderFormat::R16_TYPELESS;
    case ddspp::R16_FLOAT:
        return RenderFormat::R16_FLOAT;
    case ddspp::D16_UNORM:
        return RenderFormat::D16_UNORM;
    case ddspp::R16_UNORM:
        return RenderFormat::R16_UNORM;
    case ddspp::R16_UINT:
        return RenderFormat::R16_UINT;
    case ddspp::R16_SNORM:
        return RenderFormat::R16_SNORM;
    case ddspp::R16_SINT:
        return RenderFormat::R16_SINT;
    case ddspp::R8_TYPELESS:
        return RenderFormat::R8_TYPELESS;
    case ddspp::R8_UNORM:
    case ddspp::A8_UNORM:
        return RenderFormat::R8_UNORM;
    case ddspp::R8_UINT:
        return RenderFormat::R8_UINT;
    case ddspp::R8_SNORM:
        return RenderFormat::R8_SNORM;
    case ddspp::R8_SINT:
        return RenderFormat::R8_SINT;
    case ddspp::BC1_TYPELESS:
        return RenderFormat::BC1_TYPELESS;
    case ddspp::BC1_UNORM:
        return RenderFormat::BC1_UNORM;
    case ddspp::BC1_UNORM_SRGB:
        return RenderFormat::BC1_UNORM_SRGB;
    case ddspp::BC2_TYPELESS:
        return RenderFormat::BC2_TYPELESS;
    case ddspp::BC2_UNORM:
        return RenderFormat::BC2_UNORM;
    case ddspp::BC2_UNORM_SRGB:
        return RenderFormat::BC2_UNORM_SRGB;
    case ddspp::BC3_TYPELESS:
        return RenderFormat::BC3_TYPELESS;
    case ddspp::BC3_UNORM:
        return RenderFormat::BC3_UNORM;
    case ddspp::BC3_UNORM_SRGB:
        return RenderFormat::BC3_UNORM_SRGB;
    case ddspp::BC4_TYPELESS:
        return RenderFormat::BC4_TYPELESS;
    case ddspp::BC4_UNORM:
        return RenderFormat::BC4_UNORM;
    case ddspp::BC4_SNORM:
        return RenderFormat::BC4_SNORM;
    case ddspp::BC5_TYPELESS:
        return RenderFormat::BC5_TYPELESS;
    case ddspp::BC5_UNORM:
        return RenderFormat::BC5_UNORM;
    case ddspp::BC5_SNORM:
        return RenderFormat::BC5_SNORM;
    case ddspp::BC6H_TYPELESS:
        return RenderFormat::BC6H_TYPELESS;
    case ddspp::BC6H_UF16:
        return RenderFormat::BC6H_UF16;
    case ddspp::BC6H_SF16:
        return RenderFormat::BC6H_SF16;
    case ddspp::BC7_TYPELESS:
        return RenderFormat::BC7_TYPELESS;
    case ddspp::BC7_UNORM:
        return RenderFormat::BC7_UNORM;
    case ddspp::BC7_UNORM_SRGB:
        return RenderFormat::BC7_UNORM_SRGB;
    default:
        printf("format: %x\n", format);
        assert(false && "Unsupported format from DDS.");
        return RenderFormat::UNKNOWN;
    }
}

static bool LoadTexture(GuestTexture& texture, const uint8_t* data, size_t dataSize, RenderComponentMapping componentMapping)
{
    ddspp::Descriptor ddsDesc;
    if (ddspp::decode_header((unsigned char *)(data), ddsDesc) != ddspp::Error)
    {
        RenderTextureDesc desc;
        desc.dimension = ConvertTextureDimension(ddsDesc.type);
        desc.width = ddsDesc.width;
        desc.height = ddsDesc.height;
        desc.depth = ddsDesc.depth;
        desc.mipLevels = ddsDesc.numMips;
        desc.arraySize = ddsDesc.type == ddspp::TextureType::Cubemap ? ddsDesc.arraySize * 6 : ddsDesc.arraySize;
        desc.format = ConvertDXGIFormat(ddsDesc.format);
        desc.flags = ddsDesc.type == ddspp::TextureType::Cubemap ? RenderTextureFlag::CUBE : RenderTextureFlag::NONE;

        texture.textureHolder = g_device->createTexture(desc);
        texture.texture = texture.textureHolder.get();
        texture.layout = RenderTextureLayout::COPY_DEST;

        RenderTextureViewDesc viewDesc;
        viewDesc.format = desc.format;
        viewDesc.dimension = ConvertTextureViewDimension(ddsDesc.type);
        viewDesc.mipLevels = ddsDesc.numMips;

        if (ddsDesc.format == ddspp::A8_UNORM)
        {
            // Map A8_UNORM to R8_UNORM for compatability
            componentMapping = RenderComponentMapping(RenderSwizzle::ZERO, RenderSwizzle::ZERO, RenderSwizzle::ZERO, RenderSwizzle::R);
        }

        viewDesc.componentMapping = componentMapping;
        texture.textureView = texture.texture->createTextureView(viewDesc);
        texture.descriptorIndex = g_textureDescriptorAllocator.allocate();
        g_textureDescriptorSet->setTexture(texture.descriptorIndex, texture.texture, RenderTextureLayout::SHADER_READ, texture.textureView.get());

        texture.width = ddsDesc.width;
        texture.height = ddsDesc.height;
        texture.mipLevels = viewDesc.mipLevels;
        texture.viewDimension = viewDesc.dimension;

        struct Slice
        {
            uint32_t width;
            uint32_t height;
            uint32_t depth;
            uint32_t srcOffset;
            uint32_t dstOffset;
            uint32_t srcRowPitch;
            uint32_t dstRowPitch;
            uint32_t rowCount;
        };

        std::vector<Slice> slices;
        uint32_t curSrcOffset = 0;
        uint32_t curDstOffset = 0;

        for (uint32_t arraySlice = 0; arraySlice < desc.arraySize; arraySlice++)
        {
            for (uint32_t mipSlice = 0; mipSlice < ddsDesc.numMips; mipSlice++)
            {
                auto& slice = slices.emplace_back();

                slice.width = std::max(1u, ddsDesc.width >> mipSlice);
                slice.height = std::max(1u, ddsDesc.height >> mipSlice);
                slice.depth = std::max(1u, ddsDesc.depth >> mipSlice);
                slice.srcOffset = curSrcOffset;
                slice.dstOffset = curDstOffset;
                uint32_t rowPitch = ((slice.width + ddsDesc.blockWidth - 1) / ddsDesc.blockWidth) * ddsDesc.bitsPerPixelOrBlock;
                slice.srcRowPitch = (rowPitch + 7) / 8;
                slice.dstRowPitch = (slice.srcRowPitch + PITCH_ALIGNMENT - 1) & ~(PITCH_ALIGNMENT - 1);
                slice.rowCount = (slice.height + ddsDesc.blockHeight - 1) / ddsDesc.blockHeight;

                curSrcOffset += slice.srcRowPitch * slice.rowCount * slice.depth;
                curDstOffset += (slice.dstRowPitch * slice.rowCount * slice.depth + PLACEMENT_ALIGNMENT - 1) & ~(PLACEMENT_ALIGNMENT - 1);
            }
        }

        auto uploadBuffer = g_device->createBuffer(RenderBufferDesc::UploadBuffer(curDstOffset));
        uint8_t* mappedMemory = reinterpret_cast<uint8_t*>(uploadBuffer->map());

        for (auto& slice : slices)
        {
            const uint8_t* srcData = data + ddsDesc.headerSize + slice.srcOffset;
            uint8_t* dstData = mappedMemory + slice.dstOffset;

            if (slice.srcRowPitch == slice.dstRowPitch)
            {
                memcpy(dstData, srcData, slice.srcRowPitch * slice.rowCount * slice.depth);
            }
            else
            {
                for (size_t i = 0; i < slice.rowCount * slice.depth; i++)
                {
                    memcpy(dstData, srcData, slice.srcRowPitch);
                    srcData += slice.srcRowPitch;
                    dstData += slice.dstRowPitch;
                }
            }
        }

        uploadBuffer->unmap();

        ExecuteCopyCommandList([&]
            {
                g_copyCommandList->barriers(RenderBarrierStage::COPY, RenderTextureBarrier(texture.texture, RenderTextureLayout::COPY_DEST));

                for (size_t i = 0; i < slices.size(); i++)
                {
                    auto& slice = slices[i];

                    g_copyCommandList->copyTextureRegion(
                        RenderTextureCopyLocation::Subresource(texture.texture, i % desc.mipLevels, i / desc.mipLevels),
                        RenderTextureCopyLocation::PlacedFootprint(uploadBuffer.get(), desc.format, slice.width, slice.height, slice.depth, (slice.dstRowPitch * 8) / ddsDesc.bitsPerPixelOrBlock * ddsDesc.blockWidth, slice.dstOffset));
                }
            });

        return true;
    }
    else
    {
        int width, height;
        void* stbImage = stbi_load_from_memory(data, dataSize, &width, &height, nullptr, 4);

        if (stbImage != nullptr)
        {
            texture.textureHolder = g_device->createTexture(RenderTextureDesc::Texture2D(width, height, 1, RenderFormat::R8G8B8A8_UNORM));
            texture.texture = texture.textureHolder.get();
            texture.viewDimension = RenderTextureViewDimension::TEXTURE_2D;
            texture.layout = RenderTextureLayout::COPY_DEST;

            texture.descriptorIndex = g_textureDescriptorAllocator.allocate();
            g_textureDescriptorSet->setTexture(texture.descriptorIndex, texture.texture, RenderTextureLayout::SHADER_READ);

            uint32_t rowPitch = (width * 4 + PITCH_ALIGNMENT - 1) & ~(PITCH_ALIGNMENT - 1);
            uint32_t slicePitch = rowPitch * height;

            auto uploadBuffer = g_device->createBuffer(RenderBufferDesc::UploadBuffer(slicePitch));
            uint8_t* mappedMemory = reinterpret_cast<uint8_t*>(uploadBuffer->map());

            if (rowPitch == (width * 4))
            {
                memcpy(mappedMemory, stbImage, slicePitch);
            }
            else
            {
                auto data = reinterpret_cast<const uint8_t*>(stbImage);

                for (size_t i = 0; i < height; i++)
                {
                    memcpy(mappedMemory, data, width * 4);
                    data += width * 4;
                    mappedMemory += rowPitch;
                }
            }

            uploadBuffer->unmap();

            stbi_image_free(stbImage);

            ExecuteCopyCommandList([&]
                {
                    g_copyCommandList->barriers(RenderBarrierStage::COPY, RenderTextureBarrier(texture.texture, RenderTextureLayout::COPY_DEST));

                    g_copyCommandList->copyTextureRegion(
                        RenderTextureCopyLocation::Subresource(texture.texture, 0),
                        RenderTextureCopyLocation::PlacedFootprint(uploadBuffer.get(), RenderFormat::R8G8B8A8_UNORM, width, height, 1, rowPitch / 4, 0));
                });

            return true;
        }
    }

    return false;
}

std::unique_ptr<GuestTexture> LoadTexture(const uint8_t* data, size_t dataSize, RenderComponentMapping componentMapping)
{
    GuestTexture texture(ResourceType::Texture);

    if (LoadTexture(texture, data, dataSize, componentMapping))
        return std::make_unique<GuestTexture>(std::move(texture));

    return nullptr;
}

static void MakePictureData(GuestMyTexture* pictureData, uint8_t* data, uint32_t dataSize)
{
    if (data != nullptr)
    {
        GuestTexture texture(ResourceType::Texture);

        if (LoadTexture(texture, data, dataSize, {}))
        {
#ifdef _DEBUG
            if (pictureData->str1.size.get() > 0)
                texture.texture->setName(fmt::format("Texture {}", pictureData->str1.c_str()));
#endif
            pictureData->texture = g_memory.MapVirtual(g_userHeap.AllocPhysical<GuestTexture>(std::move(texture)));
            pictureData->width = texture.width;
            pictureData->height = texture.height;
        }
    }
}

void IndexBufferLengthMidAsmHook(PPCRegister& r3)
{
    r3.u64 *= 2;
}

static void SetResolution(be<uint32_t>* device)
{
    Video::ComputeViewportDimensions();

    uint32_t width = uint32_t(round(Video::s_viewportWidth * Config::ResolutionScale));
    uint32_t height = uint32_t(round(Video::s_viewportHeight * Config::ResolutionScale));
    device[46] = width == 0 ? 880 : width;
    device[47] = height == 0 ? 720 : height;
}

static GuestShader* g_movieVertexShader;
static GuestShader* g_moviePixelShaderHD;
static GuestShader* g_moviePixelShaderSD;

static int ScreenShaderInit(be<uint32_t>* a1)
{
    if (g_movieVertexShader == nullptr)
    {
        g_movieVertexShader = g_userHeap.AllocPhysical<GuestShader>(ResourceType::VertexShader);
    }

    if (g_moviePixelShaderHD == nullptr)
    {
        g_moviePixelShaderHD = g_userHeap.AllocPhysical<GuestShader>(ResourceType::PixelShader);
    }

    if (g_moviePixelShaderSD == nullptr)
    {
        g_moviePixelShaderSD = g_userHeap.AllocPhysical<GuestShader>(ResourceType::PixelShader);
    }

    g_moviePixelShaderHD->AddRef();
    g_moviePixelShaderSD->AddRef();
    g_movieVertexShader->AddRef();

    a1[0x12] = g_memory.MapVirtual(g_movieVertexShader);
    a1[0x51] = g_memory.MapVirtual(g_moviePixelShaderHD);
    a1[0x52] = g_memory.MapVirtual(g_moviePixelShaderSD);

    return 0;
}

// Needed for correct clearing of index buffer
static bool IsSet() {
    return true;
}

void MovieRendererMidAsmHook(PPCRegister& r3)
{
    auto device = reinterpret_cast<GuestDevice*>(g_memory.Translate(r3.u32));

    // Force linear filtering & clamp addressing
    for (size_t i = 0; i < 3; i++)
    {
        device->samplerStates[i].data[0] = (device->samplerStates[i].data[0].get() & ~0x7fc00) | 0x24800;
        device->samplerStates[i].data[3] = (device->samplerStates[i].data[3].get() & ~0x1f80000) | 0x1280000;
    }

    device->dirtyFlags[3] = device->dirtyFlags[3].get() | 0xe0000000ull;
}

// Normally, we could delay setting IsMadeOne, but the game relies on that flag
// being present to handle load priority. To work around that, we can prevent
// IsMadeAll from being set until the compilation is finished. Time for a custom flag!
enum
{
    eDatabaseDataFlags_CompilingPipelines = 0x80
};

// This is passed to pipeline compilation threads to keep the loading screen busy until 
// all of them are finished. A shared pointer makes sure the destructor is called only once.
//struct PipelineTaskToken
//{
//    PipelineTaskType type{};
//    boost::shared_ptr<Hedgehog::Database::CDatabaseData> databaseData;
//
//    PipelineTaskToken() : databaseData()
//    {
//    }
//
//    PipelineTaskToken(const PipelineTaskToken&) = delete;
//
//    PipelineTaskToken(PipelineTaskToken&& other)
//        : type(std::exchange(other.type, PipelineTaskType::Null))
//        , databaseData(std::exchange(other.databaseData, nullptr))
//    {
//    }
//
//    ~PipelineTaskToken()
//    {
//        if (type != PipelineTaskType::Null)
//        {
//            if (databaseData.get() != nullptr)
//                databaseData->m_Flags &= ~eDatabaseDataFlags_CompilingPipelines;
//
//            if ((--g_compilingPipelineTaskCount) == 0)
//                g_compilingPipelineTaskCount.notify_one();
//        }
//    }
//};

//struct PipelineStateQueueItem
//{
//    XXH64_hash_t pipelineHash;
//    PipelineState pipelineState;
//    std::shared_ptr<PipelineTaskToken> token;
//#ifdef ASYNC_PSO_DEBUG
//    std::string pipelineName;
//#endif
//};

//static moodycamel::BlockingConcurrentQueue<PipelineStateQueueItem> g_pipelineStateQueue;

static void CompilePipeline(XXH64_hash_t pipelineHash, const PipelineState& pipelineState
#ifdef ASYNC_PSO_DEBUG
    , const std::string& pipelineName
#endif
)
{
    auto pipeline = CreateGraphicsPipeline(pipelineState);
#ifdef ASYNC_PSO_DEBUG
    pipeline->setName(pipelineName);
#endif

    // Will get dropped in render thread if a different thread already managed to compile this.
    RenderCommand cmd;
    cmd.type = RenderCommandType::AddPipeline;
    cmd.addPipeline.hash = pipelineHash;
    cmd.addPipeline.pipeline = pipeline.release();
    g_renderQueue.enqueue(cmd);
}

static void PipelineCompilerThread()
{
    CrashReport::InitThread();
#ifdef _WIN32
    int threadPriority = THREAD_PRIORITY_LOWEST;
    SetThreadPriority(GetCurrentThread(), threadPriority);
    GuestThread::SetThreadName(GetCurrentThreadId(), "Pipeline Compiler Thread");
#endif

    std::unique_ptr<GuestThreadContext> ctx;

//    while (true)
//    {
//        PipelineStateQueueItem queueItem;
//        g_pipelineStateQueue.wait_dequeue(queueItem);
//
//        if (ctx == nullptr)
//            ctx = std::make_unique<GuestThreadContext>(0);
//
//#ifdef _WIN32
//        int newThreadPriority = threadPriority;
//
//        bool loading = *SWA::SGlobals::ms_IsLoading;
//        if (loading)
//            newThreadPriority = THREAD_PRIORITY_HIGHEST;
//        else
//            newThreadPriority = THREAD_PRIORITY_LOWEST;
//
//        if (newThreadPriority != threadPriority)
//        {
//            SetThreadPriority(GetCurrentThread(), newThreadPriority);
//            threadPriority = newThreadPriority;
//        }
//#endif
//
//        CompilePipeline(queueItem.pipelineHash, queueItem.pipelineState
//#ifdef ASYNC_PSO_DEBUG
//            , queueItem.pipelineName.c_str()
//#endif
//        );
//
//        std::this_thread::yield();
//    }
}

static std::vector<std::unique_ptr<std::thread>> g_pipelineCompilerThreads = []()
    {
        size_t threadCount = std::max(2u, (std::thread::hardware_concurrency() * 2) / 3);

        std::vector<std::unique_ptr<std::thread>> threads(threadCount);
        for (auto& thread : threads)
            thread = std::make_unique<std::thread>(PipelineCompilerThread);

        return threads;
    }();

static constexpr uint32_t MODEL_DATA_VFTABLE = 0x82073A44;
static constexpr uint32_t TERRAIN_MODEL_DATA_VFTABLE = 0x8211D25C;
static constexpr uint32_t PARTICLE_MATERIAL_VFTABLE = 0x8211F198;

// Allocate the shared pointer only when new compilations are happening.
// If nothing was compiled, the local "token" variable will get destructed with RAII instead.
struct PipelineTaskTokenPair
{
//    PipelineTaskToken token;
//    std::shared_ptr<PipelineTaskToken> sharedToken;
};

// Having this separate, because I don't want to lock a mutex in the render thread before
// every single draw. Might be worth profiling to see if it actually has an impact and merge them.
static xxHashMap<PipelineState> g_asyncPipelineStates;

//static void EnqueueGraphicsPipelineCompilation(
//    const PipelineState& pipelineState,
//    PipelineTaskTokenPair& tokenPair,
//    const char* name,
//    bool isPrecompiledPipeline = false)
//{
//    XXH64_hash_t hash = XXH3_64bits(&pipelineState, sizeof(pipelineState));
//    bool shouldCompile = g_asyncPipelineStates.emplace(hash, pipelineState).second;
//
//    if (shouldCompile)
//    {
//        bool loading = *SWA::SGlobals::ms_IsLoading;
//        if (!loading && isPrecompiledPipeline)
//        {
//            // We can just compile here during the logos.
//            CompilePipeline(hash, pipelineState
//#ifdef ASYNC_PSO_DEBUG
//                , fmt::format("CACHE {} {:X}", name, hash)
//#endif
//            );
//        }
//        else
//        {
//            if (tokenPair.sharedToken == nullptr && tokenPair.token.type != PipelineTaskType::Null)
//                tokenPair.sharedToken = std::make_shared<PipelineTaskToken>(std::move(tokenPair.token));
//
//            PipelineStateQueueItem queueItem;
//            queueItem.pipelineHash = hash;
//            queueItem.pipelineState = pipelineState;
//            queueItem.token = tokenPair.sharedToken;
//#ifdef ASYNC_PSO_DEBUG
//            queueItem.pipelineName = fmt::format("ASYNC {} {:X}", name, hash);
//#endif
//            g_pipelineStateQueue.enqueue(queueItem);
//        }
//    }
//
//#ifdef PSO_CACHING_CLEANUP
//    if (shouldCompile && isPrecompiledPipeline)
//    {
//        std::lock_guard lock(g_pipelineCacheMutex);
//        g_pipelineStatesToCache.emplace(hash, pipelineState);
//    }
//#endif
//
//#ifdef PSO_CACHING
//    if (!isPrecompiledPipeline)
//    {
//        std::lock_guard lock(g_pipelineCacheMutex);
//        g_pipelineStatesToCache.erase(hash);
//    }
//#endif
//}

struct CompilationArgs
{
    PipelineTaskTokenPair tokenPair;
    bool noGI{};
    bool hasMoreThanOneBone{};
    bool velocityMapQuickStep{};
    bool objectIcon{};
};

enum class MeshLayer
{
    Opaque,
    Transparent,
    PunchThrough,
    Special
};

struct Mesh
{
    uint32_t vertexSize{};
    uint32_t morphTargetVertexSize{};
    GuestVertexDeclaration* vertexDeclaration{};
//    Hedgehog::Mirage::CMaterialData* material{};
    MeshLayer layer{};
    bool morphModel{};
};

//static void CompileMeshPipeline(const Mesh& mesh, CompilationArgs& args)
//{
//    if (mesh.material == nullptr || mesh.material->m_spShaderListData.get() == nullptr)
//        return;
//
//    auto& shaderList = mesh.material->m_spShaderListData;
//
//    bool isFur = !mesh.morphModel && !args.instancing &&
//        strstr(shaderList->m_TypeAndName.c_str(), "Fur") != nullptr;
//
//    bool isSky = !mesh.morphModel && !args.instancing &&
//        strstr(shaderList->m_TypeAndName.c_str(), "Sky") != nullptr;
//
//    bool isSonicMouth = !mesh.morphModel && !args.instancing &&
//        strcmp(mesh.material->m_TypeAndName.c_str() + 2, "sonic_gm_mouth_duble") == 0 &&
//        strcmp(shaderList->m_TypeAndName.c_str() + 3, "SonicSkin_dspf[b]") == 0;
//
//    bool compiledOutsideMainFramebuffer = !args.instancing && !isFur && !isSky;
//
//    bool constTexCoord;
//    if (args.instancing)
//    {
//        constTexCoord = false;
//    }
//    else
//    {
//        constTexCoord = true;
//        if (mesh.material->m_spTexsetData.get() != nullptr)
//        {
//            for (size_t i = 1; i < mesh.material->m_spTexsetData->m_TextureList.size(); i++)
//            {
//                if (mesh.material->m_spTexsetData->m_TextureList[i]->m_TexcoordIndex !=
//                    mesh.material->m_spTexsetData->m_TextureList[0]->m_TexcoordIndex)
//                {
//                    constTexCoord = false;
//                    break;
//                }
//            }
//        }
//    }
//
//    // Shadow pipeline.
//    // if (compiledOutsideMainFramebuffer && (mesh.layer == MeshLayer::Opaque || mesh.layer == MeshLayer::PunchThrough))
//    // {
//    //     PipelineState pipelineState{};
//
//    //     if (mesh.layer == MeshLayer::PunchThrough)
//    //     {
//    //         pipelineState.vertexShader = FindShaderCacheEntry(0xDD4FA7BB53876300)->guestShader;
//    //         pipelineState.pixelShader = FindShaderCacheEntry(0xE2ECA594590DDE8B)->guestShader;
//    //     }
//    //     else
//    //     {
//    //         pipelineState.vertexShader = FindShaderCacheEntry(0x8E4BB23465BD909E)->guestShader;
//    //     }
//
//    //     pipelineState.vertexDeclaration = mesh.vertexDeclaration;
//    //     pipelineState.cullMode = mesh.material->m_DoubleSided ? RenderCullMode::NONE : RenderCullMode::BACK;
//    //     pipelineState.zFunc = RenderComparisonFunction::LESS_EQUAL;
//
//    //     if (g_capabilities.dynamicDepthBias)
//    //     {
//    //         // Put common depth bias values for reducing unnecessary calls.
//    //         if (g_backend == Backend::D3D12)
//    //         {
//    //             pipelineState.depthBias = COMMON_DEPTH_BIAS_VALUE;
//    //             pipelineState.slopeScaledDepthBias = COMMON_SLOPE_SCALED_DEPTH_BIAS_VALUE;
//    //         }
//    //     }
//    //     else
//    //     {
//    //         pipelineState.depthBias = (1 << 24) * (*reinterpret_cast<be<float>*>(g_memory.Translate(0x83302760)));
//    //         pipelineState.slopeScaledDepthBias = *reinterpret_cast<be<float>*>(g_memory.Translate(0x83302764));
//    //     }
//
//    //     pipelineState.colorWriteEnable = 0;
//    //     pipelineState.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_STRIP;
//    //     pipelineState.vertexStrides[0] = mesh.vertexSize;
//    //     pipelineState.depthStencilFormat = RenderFormat::D32_FLOAT;
//
//    //     if (mesh.layer == MeshLayer::PunchThrough)
//    //         pipelineState.specConstants |= SPEC_CONSTANT_ALPHA_TEST;
//
//    //     const char* name = (mesh.layer == MeshLayer::PunchThrough ? "MakeShadowMapTransparent" : "MakeShadowMap");
//    //     SanitizePipelineState(pipelineState);
//    //     EnqueueGraphicsPipelineCompilation(pipelineState, args.tokenPair, name);
//
//    //     // Morph models have 4 targets where unused targets default to the first vertex stream.
//    //     if (mesh.morphModel)
//    //     {
//    //         for (size_t i = 0; i < 5; i++)
//    //         {
//    //             for (size_t j = 0; j < 4; j++)
//    //                 pipelineState.vertexStrides[j + 1] = i > j ? mesh.morphTargetVertexSize : mesh.vertexSize;
//
//    //             SanitizePipelineState(pipelineState);
//    //             EnqueueGraphicsPipelineCompilation(pipelineState, args.tokenPair, name);
//    //         }
//    //     }
//    // }
//
//    // // Motion blur pipeline. We could normally do the player here only, but apparently Werehog enemies also have object blur.
//    // // TODO: Do punch through meshes get rendered?
//    // if (!mesh.morphModel && compiledOutsideMainFramebuffer && args.hasMoreThanOneBone && mesh.layer == MeshLayer::Opaque)
//    // {
//    //     PipelineState pipelineState{};
//    //     pipelineState.vertexShader = FindShaderCacheEntry(0x4620B236DC38100C)->guestShader;
//    //     pipelineState.pixelShader = FindShaderCacheEntry(0xBBDB735BEACC8F41)->guestShader;
//    //     pipelineState.vertexDeclaration = mesh.vertexDeclaration;
//    //     pipelineState.cullMode = RenderCullMode::NONE;
//    //     pipelineState.zFunc = RenderComparisonFunction::GREATER_EQUAL;
//    //     pipelineState.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_STRIP;
//    //     pipelineState.vertexStrides[0] = mesh.vertexSize;
//    //     pipelineState.renderTargetFormat = RenderFormat::R8G8B8A8_UNORM;
//    //     pipelineState.depthStencilFormat = RenderFormat::D32_FLOAT;
//    //     pipelineState.specConstants = SPEC_CONSTANT_REVERSE_Z;
//
//    //     SanitizePipelineState(pipelineState);
//    //     EnqueueGraphicsPipelineCompilation(pipelineState, args.tokenPair, "FxVelocityMap");
//
//    //     if (args.velocityMapQuickStep)
//    //     {
//    //         pipelineState.vertexShader = FindShaderCacheEntry(0x99DC3F27E402700D)->guestShader;
//    //         SanitizePipelineState(pipelineState);
//    //         EnqueueGraphicsPipelineCompilation(pipelineState, args.tokenPair, "FxVelocityMapQuickStep");
//    //     }
//    // }
//
//    uint32_t defaultStr = args.instancing ? 0x820C8734 : 0x8202DDBC; // "instancing" for instancing, "default" for regular
//    guest_stack_var<Hedgehog::Base::CStringSymbol> defaultSymbol(reinterpret_cast<const char*>(g_memory.Translate(defaultStr)));
//    auto defaultFindResult = shaderList->m_PixelShaderPermutations.find(*defaultSymbol);
//    if (defaultFindResult == shaderList->m_PixelShaderPermutations.end())
//        return;
//
//    uint32_t pixelShaderSubPermutationsToCompile = 0;
//    if (constTexCoord) pixelShaderSubPermutationsToCompile |= 0x1;
//    if (args.noGI) pixelShaderSubPermutationsToCompile |= 0x2;
//
//    if ((defaultFindResult->second.m_SubPermutations.get() & (1 << pixelShaderSubPermutationsToCompile)) == 0) pixelShaderSubPermutationsToCompile &= ~0x1;
//    if ((defaultFindResult->second.m_SubPermutations.get() & (1 << pixelShaderSubPermutationsToCompile)) == 0) pixelShaderSubPermutationsToCompile &= ~0x2;
//
//    uint32_t noneStr = mesh.morphModel ? 0x820D72F0 : 0x8200D938; // "p" for morph, "none" for regular
//    guest_stack_var<Hedgehog::Base::CStringSymbol> noneSymbol(reinterpret_cast<const char*>(g_memory.Translate(noneStr)));
//    auto noneFindResult = defaultFindResult->second.m_VertexShaderPermutations.find(*noneSymbol);
//    if (noneFindResult == defaultFindResult->second.m_VertexShaderPermutations.end())
//        return;
//
//    uint32_t vertexShaderSubPermutationsToCompile = 0;
//    if (constTexCoord) vertexShaderSubPermutationsToCompile |= 0x1;
//
//    if ((noneFindResult->second->m_SubPermutations.get() & (1 << vertexShaderSubPermutationsToCompile)) == 0)
//        vertexShaderSubPermutationsToCompile &= ~0x1;
//
//    auto vertexDeclaration = mesh.vertexDeclaration;
//    bool instancing = args.instancing || isFur;
//
//    if (instancing)
//    {
//        GuestVertexElement vertexElements[64];
//        memcpy(vertexElements, mesh.vertexDeclaration->vertexElements.get(), (mesh.vertexDeclaration->vertexElementCount - 1) * sizeof(GuestVertexElement));
//
//        if (args.instancing)
//        {
//            vertexElements[mesh.vertexDeclaration->vertexElementCount - 1] = { 1, 0, 0x2A23B9, 0, 5, 4 };
//            vertexElements[mesh.vertexDeclaration->vertexElementCount] = { 1, 12, 0x2C2159, 0, 5, 5 };
//            vertexElements[mesh.vertexDeclaration->vertexElementCount + 1] = { 1, 16, 0x2C2159, 0, 5, 6 };
//            vertexElements[mesh.vertexDeclaration->vertexElementCount + 2] = { 1, 20, 0x182886, 0, 10, 1 };
//            vertexElements[mesh.vertexDeclaration->vertexElementCount + 3] = { 2, 0, 0x2C82A1, 0, 0, 1 };
//            vertexElements[mesh.vertexDeclaration->vertexElementCount + 4] = D3DDECL_END();
//        }
//        else if (isFur)
//        {
//            vertexElements[mesh.vertexDeclaration->vertexElementCount - 1] = { 1, 0, 0x2C82A1, 0, 0, 1 };
//            vertexElements[mesh.vertexDeclaration->vertexElementCount] = { 2, 0, 0x2C83A4, 0, 0, 2 };
//            vertexElements[mesh.vertexDeclaration->vertexElementCount + 1] = D3DDECL_END();
//        }
//
//        vertexDeclaration = CreateVertexDeclarationWithoutAddRef(vertexElements);
//    }
//
//    for (auto& [pixelShaderSubPermutations, pixelShader] : defaultFindResult->second.m_PixelShaders)
//    {
//        if (pixelShader.get() == nullptr || (pixelShaderSubPermutations & 0x3) != pixelShaderSubPermutationsToCompile)
//            continue;
//
//        for (auto& [vertexShaderSubPermutations, vertexShader] : noneFindResult->second->m_VertexShaders)
//        {
//            if (vertexShader.get() == nullptr || (vertexShaderSubPermutations & 0x1) != vertexShaderSubPermutationsToCompile)
//                continue;
//
//            PipelineState pipelineState{};
//            pipelineState.vertexShader = reinterpret_cast<GuestShader*>(vertexShader->m_spCode->m_pD3DVertexShader.get());
//            pipelineState.pixelShader = reinterpret_cast<GuestShader*>(pixelShader->m_spCode->m_pD3DPixelShader.get());
//            pipelineState.vertexDeclaration = vertexDeclaration;
//            pipelineState.instancing = instancing;
//            pipelineState.zWriteEnable = !isSky && mesh.layer != MeshLayer::Transparent;
//            pipelineState.srcBlend = RenderBlend::SRC_ALPHA;
//            pipelineState.destBlend = mesh.material->m_Additive ? RenderBlend::ONE : RenderBlend::INV_SRC_ALPHA;
//            pipelineState.cullMode = mesh.material->m_DoubleSided ? RenderCullMode::NONE : RenderCullMode::BACK;
//            pipelineState.zFunc = RenderComparisonFunction::GREATER_EQUAL; // Reverse Z
//            pipelineState.alphaBlendEnable = mesh.layer == MeshLayer::Transparent || mesh.layer == MeshLayer::Special;
//            pipelineState.srcBlendAlpha = RenderBlend::SRC_ALPHA;
//            pipelineState.destBlendAlpha = RenderBlend::INV_SRC_ALPHA;
//            pipelineState.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_STRIP;
//            pipelineState.vertexStrides[0] = mesh.vertexSize;
//
//            if (args.instancing)
//            {
//                pipelineState.vertexStrides[1] = 24;
//                pipelineState.vertexStrides[2] = 4;
//            }
//            else if (isFur)
//            {
//                pipelineState.vertexStrides[1] = 4;
//                pipelineState.vertexStrides[2] = 4;
//            }
//
//            pipelineState.renderTargetFormat = RenderFormat::R16G16B16A16_FLOAT;
//            pipelineState.depthStencilFormat = RenderFormat::D32_FLOAT_S8_UINT;
//            pipelineState.sampleCount = Config::AntiAliasing != EAntiAliasing::None ? int32_t(Config::AntiAliasing.Value) : 1;
//
//            if (pipelineState.vertexDeclaration->hasR11G11B10Normal)
//                pipelineState.specConstants |= SPEC_CONSTANT_R11G11B10_NORMAL;
//
//            if (Config::GITextureFiltering == EGITextureFiltering::Bicubic)
//                pipelineState.specConstants |= SPEC_CONSTANT_BICUBIC_GI_FILTER;
//
//            if (mesh.layer == MeshLayer::PunchThrough)
//            {
//                if (Config::AntiAliasing != EAntiAliasing::None && Config::TransparencyAntiAliasing)
//                {
//                    pipelineState.enableAlphaToCoverage = true;
//                    pipelineState.specConstants |= SPEC_CONSTANT_ALPHA_TO_COVERAGE;
//                }
//                else
//                {
//                    pipelineState.specConstants |= SPEC_CONSTANT_ALPHA_TEST;
//                }
//            }
//
//            if (!isSky)
//                pipelineState.specConstants |= SPEC_CONSTANT_REVERSE_Z;
//
//            auto createGraphicsPipeline = [&](PipelineState& pipelineStateToCreate)
//                {
//                    SanitizePipelineState(pipelineStateToCreate);
//                    EnqueueGraphicsPipelineCompilation(pipelineStateToCreate, args.tokenPair, shaderList->m_TypeAndName.c_str() + 3);
//
//                    // Morph models have 4 targets where unused targets default to the first vertex stream.
//                    if (mesh.morphModel)
//                    {
//                        for (size_t i = 0; i < 5; i++)
//                        {
//                            for (size_t j = 0; j < 4; j++)
//                                pipelineStateToCreate.vertexStrides[j + 1] = i > j ? mesh.morphTargetVertexSize : mesh.vertexSize;
//
//                            SanitizePipelineState(pipelineStateToCreate);
//                            EnqueueGraphicsPipelineCompilation(pipelineStateToCreate, args.tokenPair, shaderList->m_TypeAndName.c_str() + 3);
//                        }
//                    }
//                };
//
//            createGraphicsPipeline(pipelineState);
//
//            // We cannot rely on this being accurate during loading as SceneEffect.prm.xml gets loaded a bit later.
//            bool planarReflectionEnabled = *reinterpret_cast<bool*>(g_memory.Translate(0x832FA0D8));
//            bool loading = *SWA::SGlobals::ms_IsLoading;
//            bool compileNoMsaaPipeline = pipelineState.sampleCount != 1 && (loading || planarReflectionEnabled);
//
//            auto noMsaaPipeline = pipelineState;
//            noMsaaPipeline.sampleCount = 1;
//            noMsaaPipeline.enableAlphaToCoverage = false;
//
//            if ((noMsaaPipeline.specConstants & SPEC_CONSTANT_ALPHA_TO_COVERAGE) != 0)
//            {
//                noMsaaPipeline.specConstants &= ~SPEC_CONSTANT_ALPHA_TO_COVERAGE;
//                noMsaaPipeline.specConstants |= SPEC_CONSTANT_ALPHA_TEST;
//            }
//
//            if (compileNoMsaaPipeline)
//            {
//                // Planar reflections don't use MSAA.
//                createGraphicsPipeline(noMsaaPipeline);
//            }
//
//            if (args.objectIcon)
//            {
//                // Object icons get rendered to a SDR buffer without MSAA.
//                auto iconPipelineState = noMsaaPipeline;
//                iconPipelineState.renderTargetFormat = RenderFormat::R8G8B8A8_UNORM;
//                createGraphicsPipeline(iconPipelineState);
//            }
//
//            if (isSonicMouth)
//            {
//                // Sonic's mouth switches between "SonicSkin_dspf[b]" or "SonicSkinNodeInvX_dspf[b]" depending on the view angle.
//                auto mouthPipelineState = pipelineState;
//                mouthPipelineState.vertexShader = FindShaderCacheEntry(0x689AA3140AB9EBAA)->guestShader;
//                createGraphicsPipeline(mouthPipelineState);
//
//                if (compileNoMsaaPipeline)
//                {
//                    auto noMsaaMouthPipelineState = noMsaaPipeline;
//                    noMsaaMouthPipelineState.vertexShader = mouthPipelineState.vertexShader;
//                    createGraphicsPipeline(noMsaaMouthPipelineState);
//                }
//            }
//        }
//    }
//}

//static void CompileMeshPipeline(Hedgehog::Mirage::CMeshData* mesh, MeshLayer layer, CompilationArgs& args)
//{
//    CompileMeshPipeline(Mesh
//        {
//            mesh->m_VertexSize,
//            0,
//            reinterpret_cast<GuestVertexDeclaration*>(mesh->m_VertexDeclarationPtr.m_pD3DVertexDeclaration.get()),
//            mesh->m_spMaterial.get(),
//            layer,
//            false
//        }, args);
//}

//static void CompileMeshPipeline(Hedgehog::Mirage::CMorphModelData* morphModel, Hedgehog::Mirage::CMeshIndexData* mesh, MeshLayer layer, CompilationArgs& args)
//{
//    CompileMeshPipeline(Mesh
//        {
//            morphModel->m_VertexSize,
//            morphModel->m_MorphTargetVertexSize,
//            reinterpret_cast<GuestVertexDeclaration*>(morphModel->m_VertexDeclarationPtr.m_pD3DVertexDeclaration.get()),
//            mesh->m_spMaterial.get(),
//            layer,
//            true
//        }, args);
//}

//template<typename T>
//static void CompileMeshPipelines(const T& modelData, CompilationArgs& args)
//{
//    for (auto& meshGroup : modelData.m_NodeGroupModels)
//    {
//        for (auto& mesh : meshGroup->m_OpaqueMeshes)
//        {
//            CompileMeshPipeline(mesh.get(), MeshLayer::Opaque, args);
//
//            if (args.noGI) // For models that can be shown transparent (eg. medals)
//                CompileMeshPipeline(mesh.get(), MeshLayer::Transparent, args);
//        }
//
//        for (auto& mesh : meshGroup->m_TransparentMeshes)
//            CompileMeshPipeline(mesh.get(), MeshLayer::Transparent, args);
//
//        for (auto& mesh : meshGroup->m_PunchThroughMeshes)
//            CompileMeshPipeline(mesh.get(), MeshLayer::PunchThrough, args);
//
//        for (auto& specialMeshGroup : meshGroup->m_SpecialMeshGroups)
//        {
//            for (auto& mesh : specialMeshGroup)
//                CompileMeshPipeline(mesh.get(), MeshLayer::Special, args); // TODO: Are there layer types other than water in this game??
//        }
//    }
//
//    for (auto& mesh : modelData.m_OpaqueMeshes)
//    {
//        CompileMeshPipeline(mesh.get(), MeshLayer::Opaque, args);
//
//        if (args.noGI)
//            CompileMeshPipeline(mesh.get(), MeshLayer::Transparent, args);
//    }
//
//    for (auto& mesh : modelData.m_TransparentMeshes)
//        CompileMeshPipeline(mesh.get(), MeshLayer::Transparent, args);
//
//    for (auto& mesh : modelData.m_PunchThroughMeshes)
//        CompileMeshPipeline(mesh.get(), MeshLayer::PunchThrough, args);
//
//    if constexpr (std::is_same_v<T, Hedgehog::Mirage::CModelData>)
//    {
//        for (auto& morphModel : modelData.m_MorphModels)
//        {
//            for (auto& mesh : morphModel->m_OpaqueMeshList)
//                CompileMeshPipeline(morphModel.get(), mesh.get(), MeshLayer::Opaque, args);
//
//            for (auto& mesh : morphModel->m_TransparentMeshList)
//                CompileMeshPipeline(morphModel.get(), mesh.get(), MeshLayer::Transparent, args);
//
//            for (auto& mesh : morphModel->m_PunchThroughMeshList)
//                CompileMeshPipeline(morphModel.get(), mesh.get(), MeshLayer::PunchThrough, args);
//        }
//    }
//}

//static void CompileParticleMaterialPipeline(const Hedgehog::Sparkle::CParticleMaterial& material, PipelineTaskTokenPair& tokenPair)
//{
//    auto& shaderList = material.m_spShaderListData;
//    if (shaderList.get() == nullptr)
//        return;
//
//    guest_stack_var<Hedgehog::Base::CStringSymbol> defaultSymbol(reinterpret_cast<const char*>(g_memory.Translate(0x8202DDBC)));
//    auto defaultFindResult = shaderList->m_PixelShaderPermutations.find(*defaultSymbol);
//    if (defaultFindResult == shaderList->m_PixelShaderPermutations.end())
//        return;
//
//    guest_stack_var<Hedgehog::Base::CStringSymbol> noneSymbol(reinterpret_cast<const char*>(g_memory.Translate(0x8200D938)));
//    auto noneFindResult = defaultFindResult->second.m_VertexShaderPermutations.find(*noneSymbol);
//    if (noneFindResult == defaultFindResult->second.m_VertexShaderPermutations.end())
//        return;
//
//    // All the particle models in the game come with the unoptimized format, so we can assume it.
//    uint8_t unoptimizedVertexElements[144] =
//    {
//        0x00, 0x00, 0x00, 0x00, 0x00, 0x2A, 0x23, 0xB9, 0x00, 0x00, 0x00, 0x00,
//        0x00, 0x00, 0x00, 0x0C, 0x00, 0x2A, 0x23, 0xB9, 0x00, 0x03, 0x00, 0x00,
//        0x00, 0x00, 0x00, 0x18, 0x00, 0x2A, 0x23, 0xB9, 0x00, 0x06, 0x00, 0x00,
//        0x00, 0x00, 0x00, 0x24, 0x00, 0x2A, 0x23, 0xB9, 0x00, 0x07, 0x00, 0x00,
//        0x00, 0x00, 0x00, 0x30, 0x00, 0x2C, 0x23, 0xA5, 0x00, 0x05, 0x00, 0x00,
//        0x00, 0x00, 0x00, 0x38, 0x00, 0x2C, 0x23, 0xA5, 0x00, 0x05, 0x01, 0x00,
//        0x00, 0x00, 0x00, 0x40, 0x00, 0x2C, 0x23, 0xA5, 0x00, 0x05, 0x02, 0x00,
//        0x00, 0x00, 0x00, 0x48, 0x00, 0x2C, 0x23, 0xA5, 0x00, 0x05, 0x03, 0x00,
//        0x00, 0x00, 0x00, 0x50, 0x00, 0x1A, 0x23, 0xA6, 0x00, 0x0A, 0x00, 0x00,
//        0x00, 0x00, 0x00, 0x60, 0x00, 0x1A, 0x23, 0x86, 0x00, 0x02, 0x00, 0x00,
//        0x00, 0x00, 0x00, 0x64, 0x00, 0x1A, 0x20, 0x86, 0x00, 0x01, 0x00, 0x00,
//        0x00, 0xFF, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00
//    };
//
//    auto unoptimizedVertexDeclaration = CreateVertexDeclarationWithoutAddRef(reinterpret_cast<GuestVertexElement*>(unoptimizedVertexElements));
//    auto sparkleVertexDeclaration = CreateVertexDeclarationWithoutAddRef(reinterpret_cast<GuestVertexElement*>(g_memory.Translate(0x8211F540)));
//
//    bool isMeshShader = strstr(shaderList->m_TypeAndName.c_str(), "Mesh") != nullptr;
//
//    PipelineState pipelineState{};
//    pipelineState.vertexShader = reinterpret_cast<GuestShader*>(noneFindResult->second->m_VertexShaders.begin()->second->m_spCode->m_pD3DVertexShader.get());
//    pipelineState.pixelShader = reinterpret_cast<GuestShader*>(defaultFindResult->second.m_PixelShaders.begin()->second->m_spCode->m_pD3DPixelShader.get());
//    pipelineState.vertexDeclaration = isMeshShader ? unoptimizedVertexDeclaration : sparkleVertexDeclaration;
//    pipelineState.zWriteEnable = false;
//    pipelineState.zFunc = RenderComparisonFunction::GREATER_EQUAL;
//    pipelineState.alphaBlendEnable = true;
//    pipelineState.srcBlendAlpha = RenderBlend::SRC_ALPHA;
//    pipelineState.destBlendAlpha = RenderBlend::INV_SRC_ALPHA;
//    pipelineState.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_STRIP;
//    pipelineState.vertexStrides[0] = isMeshShader ? 104 : 28;
//    pipelineState.depthStencilFormat = RenderFormat::D32_FLOAT_S8_UINT;
//    pipelineState.specConstants = SPEC_CONSTANT_REVERSE_Z;
//
//    if (pipelineState.vertexDeclaration->hasR11G11B10Normal)
//        pipelineState.specConstants |= SPEC_CONSTANT_R11G11B10_NORMAL;
//
//    switch (material.m_BlendMode.get())
//    {
//    case Hedgehog::Sparkle::CParticleMaterial::eBlendMode_Zero:
//        pipelineState.srcBlend = RenderBlend::ZERO;
//        pipelineState.destBlend = RenderBlend::ZERO;
//        break;
//    case Hedgehog::Sparkle::CParticleMaterial::eBlendMode_Typical:
//        pipelineState.srcBlend = RenderBlend::SRC_ALPHA;
//        pipelineState.destBlend = RenderBlend::INV_SRC_ALPHA;
//        break;
//    case Hedgehog::Sparkle::CParticleMaterial::eBlendMode_Add:
//        pipelineState.srcBlend = RenderBlend::SRC_ALPHA;
//        pipelineState.destBlend = RenderBlend::ONE;
//        break;
//    default:
//        pipelineState.srcBlend = RenderBlend::ONE;
//        pipelineState.destBlend = RenderBlend::ONE;
//        break;
//    }
//
//    auto createGraphicsPipeline = [&](PipelineState& pipelineStateToCreate)
//        {
//            SanitizePipelineState(pipelineStateToCreate);
//            EnqueueGraphicsPipelineCompilation(pipelineStateToCreate, tokenPair, shaderList->m_TypeAndName.c_str() + 3);
//        };
//
//    // Mesh particles can use both cull modes. Quad particles are only NONE.
//    RenderCullMode cullModes[] = { RenderCullMode::NONE, RenderCullMode::BACK };
//    uint32_t cullModeCount = isMeshShader ? std::size(cullModes) : 1;
//    RenderFormat renderTargetFormats[] = { RenderFormat::R16G16B16A16_FLOAT, RenderFormat::R8G8B8A8_UNORM };
//
//    for (size_t i = 0; i < cullModeCount; i++)
//    {
//        pipelineState.cullMode = cullModes[i];
//
//        for (auto renderTargetFormat : renderTargetFormats)
//        {
//            pipelineState.renderTargetFormat = renderTargetFormat;
//
//            if (renderTargetFormat == RenderFormat::R16G16B16A16_FLOAT)
//                pipelineState.sampleCount = Config::AntiAliasing != EAntiAliasing::None ? int32_t(Config::AntiAliasing.Value) : 1;
//            else
//                pipelineState.sampleCount = 1;
//
//            createGraphicsPipeline(pipelineState);
//
//            // Always compile no MSAA variant for particles, as the planar
//            // reflection variable isn't reliable at this time of compilation.
//            bool compileNoMsaaPipeline = pipelineState.sampleCount != 1;
//
//            auto noMsaaPipelineState = pipelineState;
//            noMsaaPipelineState.sampleCount = 1;
//
//            if (compileNoMsaaPipeline)
//                createGraphicsPipeline(noMsaaPipelineState);
//
//            if (!isMeshShader)
//            {
//                // Previous compilation was for locus particles. This one will be for quads.
//                auto quadPipelineState = pipelineState;
//                quadPipelineState.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
//                createGraphicsPipeline(quadPipelineState);
//
//                if (compileNoMsaaPipeline)
//                {
//                    auto noMsaaQuadPipelineState = noMsaaPipelineState;
//                    noMsaaQuadPipelineState.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
//                    createGraphicsPipeline(noMsaaQuadPipelineState);
//                }
//            }
//        }
//    }
//}

static std::thread::id g_mainThreadId = std::this_thread::get_id();

// SWA::CGameModeStage::ExitLoading
// PPC_FUNC_IMPL(__imp__sub_825369A0);
// PPC_FUNC(sub_825369A0)
// {
//     assert(std::this_thread::get_id() == g_mainThreadId);
//
//     // Wait for pipeline compilations to finish.
//     uint32_t value;
//     while ((value = g_compilingPipelineTaskCount.load()) != 0)
//     {
//         // Pump SDL events to prevent the OS
//         // from thinking the process is unresponsive.
//         SDL_PumpEvents();
//         SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
//
//         g_compilingPipelineTaskCount.wait(value);
//     }
//
//     __imp__sub_825369A0(ctx, base);
// }

// CModelData::CheckMadeAll
// PPC_FUNC_IMPL(__imp__sub_82E2EFB0);
// PPC_FUNC(sub_82E2EFB0)
// {   
//     if (reinterpret_cast<Hedgehog::Database::CDatabaseData*>(base + ctx.r3.u32)->m_Flags & eDatabaseDataFlags_CompilingPipelines)
//     {
//         ctx.r3.u64 = 0;
//     }
//     else
//     {
//         __imp__sub_82E2EFB0(ctx, base);
//     }
// }

// CTerrainModelData::CheckMadeAll
// PPC_FUNC_IMPL(__imp__sub_82E243D8);
// PPC_FUNC(sub_82E243D8)
// {   
//     if (reinterpret_cast<Hedgehog::Database::CDatabaseData*>(base + ctx.r3.u32)->m_Flags & eDatabaseDataFlags_CompilingPipelines)
//     {
//         ctx.r3.u64 = 0;
//     }
//     else
//     {
//         __imp__sub_82E243D8(ctx, base);
//     }
// }

// CParticleMaterial::CheckMadeAll
// PPC_FUNC_IMPL(__imp__sub_82E87598);
// PPC_FUNC(sub_82E87598)
// {   
//     if (reinterpret_cast<Hedgehog::Database::CDatabaseData*>(base + ctx.r3.u32)->m_Flags & eDatabaseDataFlags_CompilingPipelines)
//     {
//         ctx.r3.u64 = 0;
//     }
//     else
//     {
//         __imp__sub_82E87598(ctx, base);
//     }
// }

//void GetDatabaseDataMidAsmHook(PPCRegister& r1, PPCRegister& r4)
//{
//    auto& databaseData = *reinterpret_cast<boost::shared_ptr<Hedgehog::Database::CDatabaseData>*>(
//        g_memory.Translate(r1.u32 + 0x58));
//
//    if (!databaseData->IsMadeOne() && r4.u32 != NULL)
//    {
//        if (databaseData->m_pVftable.ptr == MODEL_DATA_VFTABLE)
//        {
//            // Ignore particle models, the materials they point at don't actually
//            // get used and give the threads unnecessary work.
//            bool isParticleModel = *reinterpret_cast<be<uint32_t>*>(g_memory.Translate(r4.u32 + 4)) != 5 &&
//                strncmp(databaseData->m_TypeAndName.c_str() + 2, "eff_", 4) == 0;
//
//            if (isParticleModel)
//                return;
//
//            // Adabat water is broken in original game, which they tried to fix by partially including the files in the update,
//            // which then finally fixed for real in the DLC. This confuses the async PSO compiler and causes a hang if the DLC is missing.
//            // We'll just ignore it.
//            bool isAdabatWater = strcmp(databaseData->m_TypeAndName.c_str() + 2, "evl_sea_obj_st_waterCircle") == 0;
//            if (isAdabatWater)
//                return;
//        }
//
//        databaseData->m_Flags |= eDatabaseDataFlags_CompilingPipelines;
//        EnqueuePipelineTask(PipelineTaskType::DatabaseData, databaseData);
//    }
//}

//static bool CheckMadeAll(Hedgehog::Mirage::CMeshData* meshData)
//{
//    if (!meshData->IsMadeOne())
//        return false;
//
//    if (meshData->m_spMaterial.get() != nullptr)
//    {
//        if (!meshData->m_spMaterial->IsMadeOne())
//            return false;
//
//        if (meshData->m_spMaterial->m_spTexsetData.get() != nullptr)
//        {
//            if (!meshData->m_spMaterial->m_spTexsetData->IsMadeOne())
//                return false;
//
//            for (auto& texture : meshData->m_spMaterial->m_spTexsetData->m_TextureList)
//            {
//                if (!texture->IsMadeOne())
//                    return false;
//            }
//        }
//    }
//
//    return true;
//}

template<typename T>
static bool CheckMadeAll(const T& modelData)
{
    if (!modelData.IsMadeOne())
        return false;

    for (auto& meshGroup : modelData.m_NodeGroupModels)
    {
        for (auto& mesh : meshGroup->m_OpaqueMeshes)
        {
            if (!CheckMadeAll(mesh.get()))
                return false;
        }     

        for (auto& mesh : meshGroup->m_TransparentMeshes)
        {
            if (!CheckMadeAll(mesh.get()))
                return false;
        }    

        for (auto& mesh : meshGroup->m_PunchThroughMeshes)
        {
            if (!CheckMadeAll(mesh.get()))
                return false;
        }

        for (auto& specialMeshGroup : meshGroup->m_SpecialMeshGroups)
        {
            for (auto& mesh : specialMeshGroup)
            {
                if (!CheckMadeAll(mesh.get()))
                    return false;
            }
        }
    }

    for (auto& mesh : modelData.m_OpaqueMeshes)
    {
        if (!CheckMadeAll(mesh.get()))
            return false;
    }

    for (auto& mesh : modelData.m_TransparentMeshes)
    {
        if (!CheckMadeAll(mesh.get()))
            return false;
    }

    for (auto& mesh : modelData.m_PunchThroughMeshes)
    {
        if (!CheckMadeAll(mesh.get()))
            return false;
    }

    return true;
}

//static void PipelineTaskConsumerThread()
//{
//#ifdef _WIN32
//    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
//    GuestThread::SetThreadName(GetCurrentThreadId(), "Pipeline Task Consumer Thread");
//#endif
//
//    std::vector<PipelineTask> localPipelineTaskQueue;
//    std::unique_ptr<GuestThreadContext> ctx;
//
//    while (true)
//    {
//        // Wait for tasks to arrive.
//        uint32_t pendingPipelineTaskCount;
//        while ((pendingPipelineTaskCount = g_pendingPipelineTaskCount.load()) == 0)
//            g_pendingPipelineTaskCount.wait(pendingPipelineTaskCount);
//
//        if (ctx == nullptr)
//            ctx = std::make_unique<GuestThreadContext>(0);
//
//        {
//            std::lock_guard lock(g_pipelineTaskMutex);
//            localPipelineTaskQueue.insert(localPipelineTaskQueue.end(), g_pipelineTaskQueue.begin(), g_pipelineTaskQueue.end());
//            g_pipelineTaskQueue.clear();
//        }
//
//        bool allHandled = true;
//
//        for (auto& [type, databaseData] : localPipelineTaskQueue)
//        {
//            switch (type)
//            {
//            case PipelineTaskType::DatabaseData:
//            {
//                bool ready = false;
//
//                if (databaseData->m_pVftable.ptr == MODEL_DATA_VFTABLE)
//                    ready = CheckMadeAll(*reinterpret_cast<Hedgehog::Mirage::CModelData*>(databaseData.get()));
//                else
//                    ready = databaseData->IsMadeOne();
//
//                if (ready || databaseData.unique())
//                {
//                    if (databaseData->m_pVftable.ptr == TERRAIN_MODEL_DATA_VFTABLE)
//                    {
//                        CompilationArgs args{};
//                        args.tokenPair.token.type = type;
//                        args.tokenPair.token.databaseData = databaseData;
//                        args.instancing = strncmp(databaseData->m_TypeAndName.c_str() + 3, "ins", 3) == 0;
//                        CompileMeshPipelines(*reinterpret_cast<Hedgehog::Mirage::CTerrainModelData*>(databaseData.get()), args);
//                    }
//                    else if (databaseData->m_pVftable.ptr == PARTICLE_MATERIAL_VFTABLE)
//                    {
//                        PipelineTaskTokenPair tokenPair;
//                        tokenPair.token.type = type;
//                        tokenPair.token.databaseData = databaseData;
//                        CompileParticleMaterialPipeline(*reinterpret_cast<Hedgehog::Sparkle::CParticleMaterial*>(databaseData.get()), tokenPair);
//                    }
//                    else
//                    {
//                        assert(databaseData->m_pVftable.ptr == MODEL_DATA_VFTABLE);
//
//                        auto modelData = reinterpret_cast<Hedgehog::Mirage::CModelData*>(databaseData.get());
//
//                        CompilationArgs args{};
//                        args.tokenPair.token.type = type;
//                        args.tokenPair.token.databaseData = databaseData;
//                        args.noGI = true;
//                        args.hasMoreThanOneBone = modelData->m_NodeNum > 1;
//                        args.velocityMapQuickStep = strcmp(databaseData->m_TypeAndName.c_str() + 2, "SonicRoot") == 0;
//
//                        // Check for the on screen items, eg. rings going to HUD.
//                        auto items = reinterpret_cast<xpointer<const char>*>(g_memory.Translate(0x832A8DD0));
//                        for (size_t i = 0; i < 50; i++)
//                        {
//                            if (strcmp(databaseData->m_TypeAndName.c_str() + 2, (*items).get()) == 0)
//                            {
//                                args.objectIcon = true;
//                                break;
//                            }
//                            items += 7;
//                        }
//
//                        CompileMeshPipelines(*modelData, args);
//                    }
//
//                    type = PipelineTaskType::Null;
//                    databaseData = nullptr;
//
//                    --g_pendingPipelineTaskCount;
//                }
//                else
//                {
//                    allHandled = false;
//                }
//
//                break;
//            }
//
//            case PipelineTaskType::PrecompilePipelines:
//            {
//                // Deliberately leaving the type null to account for the enqueue
//                // call not incrementing the compiling pipeline task counter.
//                PipelineTaskTokenPair tokenPair;
//
//                for (auto vertexElements : g_vertexDeclarationCache)
//                    CreateVertexDeclarationWithoutAddRef(reinterpret_cast<GuestVertexElement*>(vertexElements));
//
//                for (auto pipelineState : g_pipelineStateCache)
//                {
//                    // The hashes were reinterpret casted to pointers in the cache.
//                    pipelineState.vertexShader = FindShaderCacheEntry(reinterpret_cast<XXH64_hash_t>(pipelineState.vertexShader))->guestShader;
//
//                    if (pipelineState.pixelShader != nullptr)
//                        pipelineState.pixelShader = FindShaderCacheEntry(reinterpret_cast<XXH64_hash_t>(pipelineState.pixelShader))->guestShader;
//
//                    {
//                        std::lock_guard lock(g_vertexDeclarationMutex);
//                        pipelineState.vertexDeclaration = g_vertexDeclarations[reinterpret_cast<XXH64_hash_t>(pipelineState.vertexDeclaration)];
//                    }
//
//                    if (!g_capabilities.triangleFan && pipelineState.primitiveTopology == RenderPrimitiveTopology::TRIANGLE_FAN)
//                        pipelineState.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
//
//                    // Zero out depth bias for Vulkan, we only store common values for D3D12.
//                    if (g_capabilities.dynamicDepthBias && g_backend != Backend::D3D12)
//                    {
//                        pipelineState.depthBias = 0;
//                        pipelineState.slopeScaledDepthBias = 0.0f;
//                    }
//
//                    if (Config::GITextureFiltering == EGITextureFiltering::Bicubic)
//                        pipelineState.specConstants |= SPEC_CONSTANT_BICUBIC_GI_FILTER;
//
//                    auto createGraphicsPipeline = [&](PipelineState& pipelineStateToCreate, const char* name)
//                        {
//                            SanitizePipelineState(pipelineStateToCreate);
//                            EnqueueGraphicsPipelineCompilation(pipelineStateToCreate, tokenPair, name, true);
//                        };
//
//                    // Compile both MSAA and non MSAA variants to work with reflection maps. The render formats are an assumption but it should hold true.
//                    if (Config::AntiAliasing != EAntiAliasing::None &&
//                        pipelineState.renderTargetFormat == RenderFormat::R16G16B16A16_FLOAT &&
//                        pipelineState.depthStencilFormat == RenderFormat::D32_FLOAT_S8_UINT)
//                    {
//                        auto msaaPipelineState = pipelineState;
//                        msaaPipelineState.sampleCount = int32_t(Config::AntiAliasing.Value);
//
//                        if (Config::TransparencyAntiAliasing && (msaaPipelineState.specConstants & SPEC_CONSTANT_ALPHA_TEST) != 0)
//                        {
//                            msaaPipelineState.enableAlphaToCoverage = true;
//                            msaaPipelineState.specConstants &= ~SPEC_CONSTANT_ALPHA_TEST;
//                            msaaPipelineState.specConstants |= SPEC_CONSTANT_ALPHA_TO_COVERAGE;
//                        }
//
//                        createGraphicsPipeline(msaaPipelineState, "Precompiled Pipeline MSAA");
//                    }
//
//                    if (pipelineState.pixelShader != nullptr &&
//                        pipelineState.pixelShader->shaderCacheEntry != nullptr)
//                    {
//                        XXH64_hash_t hash = pipelineState.pixelShader->shaderCacheEntry->hash;
//
//                        // Compile the custom gaussian blur shaders that we pass to the game.
//                        if (hash == 0x4294510C775F4EE8)
//                        {
//                            for (auto& shader : g_gaussianBlurShaders)
//                            {
//                                auto newPipelineState = pipelineState;
//                                newPipelineState.pixelShader = shader.get();
//                                createGraphicsPipeline(newPipelineState, "Precompiled Gaussian Blur Pipeline");
//                            }
//                        }
//                        // Compile enhanced motion blur shader.
//                        else if (hash == 0x6B9732B4CD7E7740)
//                        {
//                            auto newPipelineState = pipelineState;
//                            newPipelineState.pixelShader = g_enhancedMotionBlurShader.get();
//                            createGraphicsPipeline(newPipelineState, "Precompiled Enhanced Motion Blur Pipeline");
//                        }
//                    }
//
//                    createGraphicsPipeline(pipelineState, "Precompiled Pipeline");
//
//                    // Compile the CSD filter shader that we pass to the game when point filtering is used.
//                    if (pipelineState.pixelShader == g_csdShader)
//                    {
//                        pipelineState.pixelShader = g_csdFilterShader.get();
//                        createGraphicsPipeline(pipelineState, "Precompiled CSD Filter Pipeline");
//                    }
//                }
//
//                type = PipelineTaskType::Null;
//                --g_pendingPipelineTaskCount;
//
//                break;
//            }
//
//            case PipelineTaskType::RecompilePipelines:
//            {
//                PipelineTaskTokenPair tokenPair;
//                tokenPair.token.type = type;
//
//                auto asyncPipelines = g_asyncPipelineStates.values();
//
//                for (auto& [hash, pipelineState] : asyncPipelines)
//                {
//                    bool alphaTest = (pipelineState.specConstants & (SPEC_CONSTANT_ALPHA_TEST | SPEC_CONSTANT_ALPHA_TO_COVERAGE)) != 0;
//                    bool msaa = pipelineState.sampleCount != 1 || (pipelineState.renderTargetFormat == RenderFormat::R16G16B16A16_FLOAT && pipelineState.depthStencilFormat == RenderFormat::D32_FLOAT_S8_UINT);
//
//                    pipelineState.sampleCount = 1;
//                    pipelineState.enableAlphaToCoverage = false;
//                    pipelineState.specConstants &= ~(SPEC_CONSTANT_BICUBIC_GI_FILTER | SPEC_CONSTANT_ALPHA_TEST | SPEC_CONSTANT_ALPHA_TO_COVERAGE);
//
//                    if (msaa && Config::AntiAliasing != EAntiAliasing::None)
//                    {
//                        pipelineState.sampleCount = int32_t(Config::AntiAliasing.Value);
//
//                        if (alphaTest)
//                        {
//                            if (Config::TransparencyAntiAliasing)
//                            {
//                                pipelineState.enableAlphaToCoverage = true;
//                                pipelineState.specConstants |= SPEC_CONSTANT_ALPHA_TO_COVERAGE;
//                            }
//                            else
//                            {
//                                pipelineState.specConstants |= SPEC_CONSTANT_ALPHA_TEST;
//                            }
//                        }
//                    }
//                    else if (alphaTest)
//                    {
//                        pipelineState.specConstants |= SPEC_CONSTANT_ALPHA_TEST;
//                    }
//
//                    if (Config::GITextureFiltering == EGITextureFiltering::Bicubic)
//                        pipelineState.specConstants |= SPEC_CONSTANT_BICUBIC_GI_FILTER;
//
//                    SanitizePipelineState(pipelineState);
//                    EnqueueGraphicsPipelineCompilation(pipelineState, tokenPair, "Recompiled Pipeline State");
//                }
//
//                type = PipelineTaskType::Null;
//                --g_pendingPipelineTaskCount;
//
//                break;
//            }
//            }
//        }
//
//        if (allHandled)
//            localPipelineTaskQueue.clear();
//
//        std::this_thread::yield();
//    }
//}

//static std::thread g_pipelineTaskConsumerThread(PipelineTaskConsumerThread);

#ifdef ASYNC_PSO_DEBUG

// PPC_FUNC_IMPL(__imp__sub_82E33330);
// PPC_FUNC(sub_82E33330)
// {
//     auto vertexShaderCode = reinterpret_cast<Hedgehog::Mirage::CVertexShaderCodeData*>(g_memory.Translate(ctx.r4.u32));
//     __imp__sub_82E33330(ctx, base);
//     reinterpret_cast<GuestShader*>(vertexShaderCode->m_pD3DVertexShader.get())->name = vertexShaderCode->m_TypeAndName.c_str() + 3;
// }

// PPC_FUNC_IMPL(__imp__sub_82E328D8);
// PPC_FUNC(sub_82E328D8)
// {
//     auto pixelShaderCode = reinterpret_cast<Hedgehog::Mirage::CPixelShaderCodeData*>(g_memory.Translate(ctx.r4.u32));
//     __imp__sub_82E328D8(ctx, base);
//     reinterpret_cast<GuestShader*>(pixelShaderCode->m_pD3DPixelShader.get())->name = pixelShaderCode->m_TypeAndName.c_str() + 2;
// }

#endif

#ifdef PSO_CACHING
class SDLEventListenerForPSOCaching : public SDLEventListener
{
public:
    bool OnSDLEvent(SDL_Event* event) override 
    {
        if (event->type != SDL_EVENT_QUIT)
            return false;

        std::lock_guard lock(g_pipelineCacheMutex);
        if (g_pipelineStatesToCache.empty())
            return false;

        FILE* f = fopen("send_this_file_to_skyth.txt", "ab");
        if (f != nullptr)
        {
            ankerl::unordered_dense::set<GuestVertexDeclaration*> vertexDeclarations;
            xxHashMap<PipelineState> pipelineStatesToCache;

            for (auto& [hash, pipelineState] : g_pipelineStatesToCache)
            {
                if (pipelineState.vertexShader->shaderCacheEntry == nullptr ||
                    (pipelineState.pixelShader != nullptr && pipelineState.pixelShader->shaderCacheEntry == nullptr))
                {
                    continue;
                }

                vertexDeclarations.emplace(pipelineState.vertexDeclaration);

                // Mask out the config options.
                pipelineState.sampleCount = 1;
                pipelineState.enableAlphaToCoverage = false;

                if ((pipelineState.specConstants & SPEC_CONSTANT_ALPHA_TO_COVERAGE) != 0)
                {
                    pipelineState.specConstants &= ~SPEC_CONSTANT_ALPHA_TO_COVERAGE;
                    pipelineState.specConstants |= SPEC_CONSTANT_ALPHA_TEST;
                }

                pipelineStatesToCache.emplace(XXH3_64bits(&pipelineState, sizeof(pipelineState)), pipelineState);
            }

            for (auto vertexDeclaration : vertexDeclarations)
            {
                fmt::print(f, "static uint8_t g_vertexElements_{:016X}[] = {{", vertexDeclaration->hash);

                auto bytes = reinterpret_cast<uint8_t*>(vertexDeclaration->vertexElements.get());
                for (size_t i = 0; i < vertexDeclaration->vertexElementCount * sizeof(GuestVertexElement); i++)
                    fmt::print(f, "0x{:X},", bytes[i]);

                fmt::println(f, "}};");
            }

            for (auto& [pipelineHash, pipelineState] : pipelineStatesToCache)
            {
                fmt::println(f, "{{ "
                    "reinterpret_cast<GuestShader*>(0x{:X}),"
                    "reinterpret_cast<GuestShader*>(0x{:X}),"
                    "reinterpret_cast<GuestVertexDeclaration*>(0x{:X}),"
                    "{},"
                    "{},"
                    "{},"
                    "{},"
                    "RenderBlend::{},"
                    "RenderBlend::{},"
                    "RenderCullMode::{},"
                    "RenderFrontFace::{},"
                    "RenderComparisonFunction::{},"
                    "RenderComparisonFunction::{},"
                    "RenderStencilOp::{},"
                    "RenderStencilOp::{},"
                    "RenderStencilOp::{},"
                    "RenderComparisonFunction::{},"
                    "RenderStencilOp::{},"
                    "RenderStencilOp::{},"
                    "RenderStencilOp::{},"
                    "{},"
                    "{},"
                    "{},"
                    "{},"
                    "RenderBlendOperation::{},"
                    "{},"
                    "{},"
                    "RenderBlend::{},"
                    "RenderBlend::{},"
                    "RenderBlendOperation::{},"
                    "0x{:X},"
                    "RenderPrimitiveTopology::{},"
                    "{{ {},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{} }},"
                    "RenderFormat::{},"
                    "RenderFormat::{},"
                    "{},"
                    "{},"
                    "0x{:X} }},",
                    pipelineState.vertexShader->shaderCacheEntry->hash,
                    pipelineState.pixelShader != nullptr ? pipelineState.pixelShader->shaderCacheEntry->hash : 0,
                    pipelineState.vertexDeclaration->hash,
                    pipelineState.zEnable,
                    pipelineState.zWriteEnable,
                    pipelineState.stencilEnable,
                    pipelineState.stencilTwoSided,
                    magic_enum::enum_name(pipelineState.srcBlend),
                    magic_enum::enum_name(pipelineState.destBlend),
                    magic_enum::enum_name(pipelineState.cullMode),
                    magic_enum::enum_name(pipelineState.frontFace),
                    magic_enum::enum_name(pipelineState.zFunc),
                    magic_enum::enum_name(pipelineState.stencilFunc),
                    magic_enum::enum_name(pipelineState.stencilFail),
                    magic_enum::enum_name(pipelineState.stencilZFail),
                    magic_enum::enum_name(pipelineState.stencilPass),
                    magic_enum::enum_name(pipelineState.stencilFuncCCW),
                    magic_enum::enum_name(pipelineState.stencilFailCCW),
                    magic_enum::enum_name(pipelineState.stencilZFailCCW),
                    magic_enum::enum_name(pipelineState.stencilPassCCW),
                    pipelineState.stencilMask,
                    pipelineState.stencilWriteMask,
                    pipelineState.stencilRef,
                    pipelineState.alphaBlendEnable,
                    magic_enum::enum_name(pipelineState.blendOp),
                    pipelineState.slopeScaledDepthBias,
                    pipelineState.depthBias,
                    magic_enum::enum_name(pipelineState.srcBlendAlpha),
                    magic_enum::enum_name(pipelineState.destBlendAlpha),
                    magic_enum::enum_name(pipelineState.blendOpAlpha),
                    pipelineState.colorWriteEnable,
                    magic_enum::enum_name(pipelineState.primitiveTopology),
                    pipelineState.vertexStrides[0],
                    pipelineState.vertexStrides[1],
                    pipelineState.vertexStrides[2],
                    pipelineState.vertexStrides[3],
                    pipelineState.vertexStrides[4],
                    pipelineState.vertexStrides[5],
                    pipelineState.vertexStrides[6],
                    pipelineState.vertexStrides[7],
                    pipelineState.vertexStrides[8],
                    pipelineState.vertexStrides[9],
                    pipelineState.vertexStrides[10],
                    pipelineState.vertexStrides[11],
                    pipelineState.vertexStrides[12],
                    pipelineState.vertexStrides[13],
                    pipelineState.vertexStrides[14],
                    pipelineState.vertexStrides[15],
                    magic_enum::enum_name(pipelineState.renderTargetFormat),
                    magic_enum::enum_name(pipelineState.depthStencilFormat),
                    pipelineState.sampleCount,
                    pipelineState.enableAlphaToCoverage,
                    pipelineState.specConstants);
            }

            fclose(f);
        }

        return false;
    }
};
SDLEventListenerForPSOCaching g_sdlEventListenerForPSOCaching;
#endif

void VideoConfigValueChangedCallback(IConfigDef* config)
{
    // Config options that require internal resolution resize
    g_needsResize |=
        config == &Config::AspectRatio ||
        config == &Config::ResolutionScale;

    if (g_needsResize)
        Video::ComputeViewportDimensions();
}

// There is a bug on AMD where restart indices cause incorrect culling and prevent some triangles from being rendered.
// This seems to happen on both Windows AMD drivers and Mesa. Converting restart indices to degenerate triangles fixes it.
static void ConvertToDegenerateTriangles(uint16_t* indices, uint32_t indexCount, uint16_t*& newIndices, uint32_t& newIndexCount)
{
    newIndices = reinterpret_cast<uint16_t*>(g_userHeap.Alloc(indexCount * sizeof(uint16_t) * 3));
    newIndexCount = 0;

    bool stripStart = true;
    uint32_t stripSize = 0;
    uint16_t lastIndex = 0;

    for (uint32_t i = 0; i < indexCount; i++)
    {
        uint16_t index = indices[i];
        if (index == 0xFFFF)
        {
            if ((stripSize % 2) != 0)
                newIndices[newIndexCount++] = lastIndex;

            stripStart = true;
            stripSize = 0;
        }
        else 
        {
            if (stripStart && newIndexCount != 0)
            {
                newIndices[newIndexCount++] = lastIndex;
                newIndices[newIndexCount++] = index;
            }

            newIndices[newIndexCount++] = index;
            stripStart = false;
            ++stripSize;
            lastIndex = index;
        }
    }
}

struct MeshResource
{
    RELIBERTY_INSERT_PADDING(0x4);
    be<uint32_t> indexCount;
    be<uint32_t> indices;
};

static std::vector<uint16_t*> g_newIndicesToFree;

// Hedgehog::Mirage::CMeshData::Make
// PPC_FUNC_IMPL(__imp__sub_82E44AF8);
// PPC_FUNC(sub_82E44AF8)
// {
//     uint16_t* newIndicesToFree = nullptr;

//     auto databaseData = reinterpret_cast<Hedgehog::Database::CDatabaseData*>(base + ctx.r3.u32);
//     if (g_triangleStripWorkaround && !databaseData->IsMadeOne())
//     {
//         auto meshResource = reinterpret_cast<MeshResource*>(base + ctx.r4.u32);

//         if (meshResource->indexCount != 0)
//         {
//             uint16_t* newIndices;
//             uint32_t newIndexCount;

//             ConvertToDegenerateTriangles(
//                 reinterpret_cast<uint16_t*>(base + meshResource->indices),
//                 meshResource->indexCount,
//                 newIndices,
//                 newIndexCount);

//             meshResource->indexCount = newIndexCount;
//             meshResource->indices = static_cast<uint32_t>(reinterpret_cast<uint8_t*>(newIndices) - base);

//             if (PPC_LOAD_U32(0x83396E98) != NULL)
//             {
//                 // If index buffers are getting merged, new indices need to survive until the merge happens.
//                 g_newIndicesToFree.push_back(newIndices);
//             }
//             else 
//             {
//                 // Otherwise, we can free it immediately.
//                 newIndicesToFree = newIndices;
//             }
//         }
//     }

//     __imp__sub_82E44AF8(ctx, base);

//     if (newIndicesToFree != nullptr)
//         g_userHeap.Free(newIndicesToFree);
// }

// Hedgehog::Mirage::CShareVertexBuffer::Reset
// PPC_FUNC_IMPL(__imp__sub_82E250D0);
// PPC_FUNC(sub_82E250D0)
// {
//     __imp__sub_82E250D0(ctx, base);

//     for (auto newIndicesToFree : g_newIndicesToFree)
//         g_userHeap.Free(newIndicesToFree);

//     g_newIndicesToFree.clear();
// }

struct LightAndIndexBufferResourceV1
{
    RELIBERTY_INSERT_PADDING(0x4);
    be<uint32_t> indexCount;
    be<uint32_t> indices;
};

// Hedgehog::Mirage::CLightAndIndexBufferData::MakeV1
// PPC_FUNC_IMPL(__imp__sub_82E3AFC8);
// PPC_FUNC(sub_82E3AFC8)
// {
//     uint16_t* newIndices = nullptr;

//     auto databaseData = reinterpret_cast<Hedgehog::Database::CDatabaseData*>(base + ctx.r3.u32);
//     if (g_triangleStripWorkaround && !databaseData->IsMadeOne())
//     {
//         auto lightAndIndexBufferResource = reinterpret_cast<LightAndIndexBufferResourceV1*>(base + ctx.r4.u32);

//         if (lightAndIndexBufferResource->indexCount != 0)
//         {
//             uint32_t newIndexCount;

//             ConvertToDegenerateTriangles(
//                 reinterpret_cast<uint16_t*>(base + lightAndIndexBufferResource->indices),
//                 lightAndIndexBufferResource->indexCount,
//                 newIndices,
//                 newIndexCount);

//             lightAndIndexBufferResource->indexCount = newIndexCount;
//             lightAndIndexBufferResource->indices = static_cast<uint32_t>(reinterpret_cast<uint8_t*>(newIndices) - base);
//         }
//     }

//     __imp__sub_82E3AFC8(ctx, base);

//     if (newIndices != nullptr)
//         g_userHeap.Free(newIndices);
// }

struct LightAndIndexBufferResourceV5
{
    RELIBERTY_INSERT_PADDING(0x8);
    be<uint32_t> indexCount;
    be<uint32_t> indices;
};

// Hedgehog::Mirage::CLightAndIndexBufferData::MakeV5
// PPC_FUNC_IMPL(__imp__sub_82E3B1C0);
// PPC_FUNC(sub_82E3B1C0)
// {
//     uint16_t* newIndices = nullptr;

//     auto databaseData = reinterpret_cast<Hedgehog::Database::CDatabaseData*>(base + ctx.r3.u32);
//     if (g_triangleStripWorkaround && !databaseData->IsMadeOne())
//     {
//         auto lightAndIndexBufferResource = reinterpret_cast<LightAndIndexBufferResourceV5*>(base + ctx.r4.u32);

//         if (lightAndIndexBufferResource->indexCount != 0)
//         {
//             uint32_t newIndexCount;

//             ConvertToDegenerateTriangles(
//                 reinterpret_cast<uint16_t*>(base + lightAndIndexBufferResource->indices),
//                 lightAndIndexBufferResource->indexCount,
//                 newIndices,
//                 newIndexCount);

//             lightAndIndexBufferResource->indexCount = newIndexCount;
//             lightAndIndexBufferResource->indices = static_cast<uint32_t>(reinterpret_cast<uint8_t*>(newIndices) - base);
//         }
//     }

//     __imp__sub_82E3B1C0(ctx, base);

//     if (newIndices != nullptr)
//         g_userHeap.Free(newIndices);
// }

// =============================================================================
// GTA IV D3D Function Hooks
// GTA IV D3D functions are in the 0x829D.... and 0x829E.... address range.
// These addresses were identified by analyzing the PPC recomp code.
// =============================================================================

// Device creation - This one calls VdInitializeEngines which we hook separately
// sub_829D87E8 is not CreateDevice: it is a GPU fence wait (writes one PM4 packet, kicks the
// ring, spins on device+11000). Replacing it broke the game; the GPU fences are now executed by
// gpu/command_processor.cpp. The real device creation stays the game's own for now.
// GUEST_FUNCTION_HOOK(sub_829D87E8, CreateDevice);

// =============================================================================
// GTA IV Shader System Stubs
// The shader lookup system at 0x827E/0x827F can get stuck in infinite loops
// during initialization. For now, we stub the outer effect manager function
// to return success without actually loading shaders. This allows the game
// to proceed past initialization. Proper shader loading needs to be implemented.
// =============================================================================

// Effect manager initialization - stub
// This prevents the infinite loop in shader lookup
// Address 0x8285E048 is the effect manager that tries to load shaders
// 
// The function takes:
// - r3: Effect manager context
// - r4: Output pointer for effect data (stored in r31)
//
// The output structure appears to be at least 0x60 bytes based on the PPC code.
// We need to return SUCCESS (1) and set up a valid-looking structure so the
// game doesn't fall back to manual directory enumeration which causes garbage
// path issues.
//
// Structure layout (partial, from PPC analysis):
// - Offset 0x00: Flags or status (set to non-zero to indicate "loaded")
// - Various other fields we don't fully understand
//
// By returning success with a "valid" structure, the game should proceed
// instead of trying to enumerate directories.
static uint32_t EffectManagerStub(be<uint32_t>* effectContext, be<uint32_t>* outputPtr)
{
    static int callCount = 0;
    ++callCount;
    
    // Log first 10 calls and then every 100th call
    if (callCount <= 10 || callCount % 100 == 0) {
        LOGF_WARNING("EffectManager::Load STUBBED call #{} - ctx=0x{:08X} out=0x{:08X}", 
            callCount, 
            effectContext ? g_memory.MapVirtual(effectContext) : 0,
            outputPtr ? g_memory.MapVirtual(outputPtr) : 0);
    }
    
    // The garbage path comes from the effectContext containing a filename.
    // When we zeroed all of effectContext, the game hung - it needs some of that state.
    // 
    // Looking at the log: after EffectManager, the game tries to load "\\" (just backslash).
    // This suggests there's a filename field in effectContext that got read.
    // 
    // Instead of zeroing everything, we need to find where the filename is stored.
    // The effectContext is at 0x80268230. Let me log what's in it before and after.
    
    if (callCount <= 3 && effectContext) {
        // Log first few uint32s of effectContext
        LOGF_WARNING("EffectManager - effectContext dwords: 0=0x{:08X} 1=0x{:08X} 2=0x{:08X} 3=0x{:08X}", 
            effectContext[0].get(), effectContext[1].get(), effectContext[2].get(), effectContext[3].get());
        LOGF_WARNING("EffectManager - effectContext dwords: 4=0x{:08X} 5=0x{:08X} 6=0x{:08X} 7=0x{:08X}", 
            effectContext[4].get(), effectContext[5].get(), effectContext[6].get(), effectContext[7].get());
        
        // Try to read strings from the pointer addresses - may need to follow multiple levels
        for (int i = 0; i < 8; i += 2) {
            uint32_t guestPtr = effectContext[i].get();
            if (guestPtr >= 0x80000000 && guestPtr < 0x90000000) {
                // Valid guest address range, read bytes at that address
                const uint8_t* hostPtr = reinterpret_cast<const uint8_t*>(g_memory.Translate(guestPtr));
                if (hostPtr) {
                    // Read as big-endian uint32s (these are likely more pointers)
                    uint32_t val0 = (hostPtr[0] << 24) | (hostPtr[1] << 16) | (hostPtr[2] << 8) | hostPtr[3];
                    uint32_t val1 = (hostPtr[4] << 24) | (hostPtr[5] << 16) | (hostPtr[6] << 8) | hostPtr[7];
                    
                    LOGF_WARNING("EffectManager - effectContext[{}]=0x{:08X} -> ptrs: 0x{:08X} 0x{:08X}",
                        i, guestPtr, val0, val1);
                    
                    // Follow the first pointer one more level
                    if (val0 >= 0x80000000 && val0 < 0x90000000) {
                        const char* strPtr = reinterpret_cast<const char*>(g_memory.Translate(val0));
                        if (strPtr) {
                            char buf[64] = {0};
                            bool valid = true;
                            for (int j = 0; j < 63 && strPtr[j]; ++j) {
                                if (strPtr[j] < 32 || static_cast<unsigned char>(strPtr[j]) > 127) {
                                    valid = false;
                                    break;
                                }
                                buf[j] = strPtr[j];
                            }
                            if (valid && buf[0]) {
                                LOGF_WARNING("EffectManager - effectContext[{}] -> *ptr0 = string: '{}'", i, buf);
                            } else {
                                // Dump hex if not valid string
                                LOGF_WARNING("EffectManager - effectContext[{}] -> *ptr0 = hex: {:02X} {:02X} {:02X} {:02X}",
                                    i, (uint8_t)strPtr[0], (uint8_t)strPtr[1], (uint8_t)strPtr[2], (uint8_t)strPtr[3]);
                            }
                        }
                    }
                }
            }
        }
    }
    
    // The effectContext contains pointers at offsets 0, 2, 4, 6 (indices 0, 2, 4, 6)
    // These point to guest memory which contains garbage (0xCDCDCDCD indicates uninitialized heap)
    // 
    // IMPORTANT: Don't zero these! Zeroing them causes the game to hang.
    // The garbage path issue is now handled at the ResolvePath level where we
    // detect and reject paths with garbage characters (>127 or <32).
    //
    // Let the effectContext pass through and rely on path validation to catch garbage.
    
    // Set up output structure to indicate success
    if (outputPtr) {
        memset(outputPtr, 0, 0x60);
        // Set status to "loaded" so game proceeds with shader system
        outputPtr[0] = 1;  // Status: loaded
        
        if (callCount <= 5) {
            LOGF_WARNING("EffectManager::Load - Set up SUCCESS stub at 0x{:08X}", 
                g_memory.MapVirtual(outputPtr));
        }
    }
    
    // Return 1 (success) to let the game proceed with shader loading
    return 1;
}

// Stub the effect manager that causes infinite shader lookup loops
// This is a temporary fix until proper shader loading is implemented
// Disabled: worked around the shader lookup loop caused by the double-decrypted RPF TOCs.
// GUEST_FUNCTION_HOOK(sub_8285E048, EffectManagerStub);

// =============================================================================
// GTA IV GPU Memory Allocation Stubs
// The Xbox 360 GPU memory allocation functions (sub_829DFAD8, etc.) don't work
// in the recompiled environment. We stub them to return success and provide
// dummy memory locations until proper GPU resource creation is implemented.
// =============================================================================

// GPU memory allocation stub - returns success with small offset
// Original function at 0x829DFAD8 tries to allocate GPU memory for vertex/index buffers
// Parameters: r3 = size, r4 = pointer to uint32_t to write offset
// Returns: 1 for success, 0 for failure
//
// The original function returns an OFFSET into a GPU memory pool (small values like 0, 720, etc.)
// The caller checks if (offset + size > 2048) and rejects if too large.
// We return small sequential offsets to pass this check.
static uint32_t GpuMemAllocStub(uint32_t size, be<uint32_t>* outOffset)
{
    static int allocCount = 0;
    static uint32_t currentOffset = 0;  // Track current offset in "virtual" GPU pool
    ++allocCount;
    
    if (allocCount <= 10 || allocCount % 100 == 0) {
        LOGF_WARNING("GpuMemAlloc #{} - size={:#x}, returning offset={:#x}", 
                     allocCount, size, currentOffset);
    }
    
    // Return the current offset (the caller expects a small offset into GPU memory pool)
    if (outOffset) {
        *outOffset = currentOffset;
    }
    
    // Advance the offset for next allocation (align to 16)
    // Wrap around if we get too big to avoid potential overflow issues
    currentOffset += (size + 15) & ~15u;
    if (currentOffset > 0x100000) {  // Reset at 1MB to avoid issues
        currentOffset = 0;
    }
    
    return 1; // Return success
}

// Hook the GPU memory allocation function that's causing the hang
// Disabled: worked around the hang from GPU fences never completing (see command_processor.cpp).
// GUEST_FUNCTION_HOOK(sub_829DFAD8, GpuMemAllocStub);

// =============================================================================
// GTA IV Resource Creation 
// For now, we let the game's own CreateVertexBuffer/CreateTexture run, but 
// our GpuMemAllocStub above provides fake GPU memory addresses. The game's
// internal structures will be properly initialized this way.
//
// NOTE: The resource hooks below are DISABLED - they were returning incompatible
// structures that caused crashes. Instead, we stub the low-level GPU memory
// allocator (sub_829DFAD8) which lets the game's own initialization code run.
// =============================================================================
#if 0 // DISABLED - let game's own init run with stubbed GPU memory
static GuestBuffer* GTAIV_CreateVertexBuffer(uint32_t device, uint32_t length, uint32_t usage, uint32_t pool, uint32_t unknown)
{
    static int createCount = 0;
    ++createCount;
    
    if (createCount <= 20 || createCount % 100 == 0) {
        LOGF_WARNING("GTAIV_CreateVertexBuffer #{} - device={:#x} length={:#x} usage={:#x} pool={:#x}", 
                     createCount, device, length, usage, pool);
    }
    
    // Allocate a proper GuestBuffer using the existing infrastructure
    auto buffer = g_userHeap.AllocPhysical<GuestBuffer>(ResourceType::VertexBuffer);
    if (!buffer) {
        LOGN_ERROR("Failed to allocate GuestBuffer for vertex buffer");
        return nullptr;
    }
    
    // Create actual GPU buffer  
    buffer->buffer = g_device->createBuffer(RenderBufferDesc::VertexBuffer(length, GetBufferHeapType(), RenderBufferFlag::INDEX));
    buffer->dataSize = length;
    
#ifdef _DEBUG 
    buffer->buffer->setName(fmt::format("GTA4 Vertex Buffer {:X}", g_memory.MapVirtual(buffer)));
#endif
    
    return buffer;
}

static GuestTexture* GTAIV_CreateTexture(uint32_t device, uint32_t width, uint32_t height, uint32_t levels, uint32_t usage, uint32_t format, uint32_t pool)
{
    static int createCount = 0;
    ++createCount;
    
    if (createCount <= 20 || createCount % 100 == 0) {
        LOGF_WARNING("GTAIV_CreateTexture #{} - {}x{} levels={} format={:#x}", 
                     createCount, width, height, levels, format);
    }
    
    auto texture = g_userHeap.AllocPhysical<GuestTexture>(ResourceType::Texture);
    if (!texture) {
        LOGN_ERROR("Failed to allocate GuestTexture");
        return nullptr;
    }
    
    RenderTextureDesc desc;
    desc.dimension = RenderTextureDimension::TEXTURE_2D;
    desc.width = std::max(1u, width);
    desc.height = std::max(1u, height);
    desc.depth = 1;
    desc.mipLevels = std::max(1u, levels);
    desc.arraySize = 1;
    desc.multisampling.sampleCount = RenderSampleCount::COUNT_1;
    desc.format = ConvertFormat(format);
    desc.flags = RenderTextureFlag::NONE;
    
    texture->textureHolder = g_device->createTexture(desc);
    texture->texture = texture->textureHolder.get();
    texture->width = desc.width;
    texture->height = desc.height;
    texture->depth = 1;
    texture->mipLevels = desc.mipLevels;
    texture->format = desc.format;
    
#ifdef _DEBUG
    texture->texture->setName(fmt::format("GTA4 Texture {:X}", g_memory.MapVirtual(texture)));
#endif
    
    return texture;
}

GUEST_FUNCTION_HOOK(sub_829D3520, GTAIV_CreateVertexBuffer);
GUEST_FUNCTION_HOOK(sub_829D3400, GTAIV_CreateTexture);
#endif

// NOTE: The following hooks are DISABLED because the functions have different  
// parameter layouts than expected. Need to analyze the actual calling conventions
// in GTA IV's D3D wrapper layer before enabling these.
#if 0 // DISABLED - parameter layout investigation needed
// Resource creation functions
GUEST_FUNCTION_HOOK(sub_829D3400, CreateTexture);  // Allocates 52-byte GuestTexture struct
GUEST_FUNCTION_HOOK(sub_829D3520, CreateVertexBuffer);  // Allocates 48-byte GuestBuffer struct
// TODO: Find CreateIndexBuffer address (likely similar to CreateVertexBuffer pattern)

// Surface descriptor functions
GUEST_FUNCTION_HOOK(sub_829D3648, GetSurfaceDesc);

// Texture locking
GUEST_FUNCTION_HOOK(sub_829D6560, LockTextureRect);
GUEST_FUNCTION_HOOK(sub_829D6690, UnlockTextureRect);

// Buffer locking
GUEST_FUNCTION_HOOK(sub_829D6830, LockVertexBuffer);
GUEST_FUNCTION_HOOK(sub_829D69D8, UnlockVertexBuffer);
#endif

// Checks that a shader the game creates is in the recompiled shader cache (same XXH3 hash
// XenosRecomp uses). Called from hooks/gpu_hooks.cpp.
void Video::CheckGuestShader(uint8_t* base, uint32_t container, const char* kind)
{
    static std::atomic<uint32_t> s_hits{ 0 };
    static std::atomic<uint32_t> s_misses{ 0 };

    const auto* function = reinterpret_cast<const be<uint32_t>*>(base + container);
    const uint32_t size = function[1] + function[2];
    const XXH64_hash_t hash = XXH3_64bits(function, size);
    const bool hit = FindShaderCacheEntry(hash) != nullptr;
    const uint32_t hits = hit ? ++s_hits : s_hits.load();
    const uint32_t misses = hit ? s_misses.load() : ++s_misses;

    if (!hit && misses <= 20)
        LOGF_WARNING("[ShaderCache] MISS {} container=0x{:08X} flags=0x{:08X} size={} hash=0x{:016X}", kind, container, uint32_t(function[0]), size, hash);
    if ((hits + misses) <= 3 || ((hits + misses) % 200) == 0)
        LOGF_IMPL(Utility, "ShaderCache", "{} shaders created: {} in cache, {} missing ({} cache entries)", hits + misses, hits, misses, g_shaderCacheEntryCount);
}

// D3D copies the container's microcode (its physical part) to GPU memory and keeps the address in
// the shader object; the command stream loads it from there (IM_LOAD). Vertex shaders get their
// vertex fetch instructions patched in place when bound, so the address, not the content, is what
// identifies the shader later.
void Video::RegisterGuestShader(uint8_t* base, uint32_t container, uint32_t object, uint32_t objectSize)
{
    if (object == 0)
        return;
    const auto* function = reinterpret_cast<const be<uint32_t>*>(base + container);
    const uint8_t* microcode = base + container + function[1];
    const uint32_t microcodeSize = function[2];
    const auto* words = reinterpret_cast<const be<uint32_t>*>(base + object);
    for (uint32_t i = 0; i < objectSize / 4; i++)
    {
        const uint32_t address = words[i];
        if (address == 0 || (address >= 0x20000000 && address < 0xA0000000))
            continue;
        const uint32_t guest = GpuCP::GpuToGuest(address & 0x1FFFFFFF);
        if (memcmp(base + guest, microcode, microcodeSize) == 0)
        {
            // IM_LOAD points at the shader code, which starts physicalOffset bytes into the copy.
            const uint32_t shaderOffset = function[6];
            const uint32_t physicalOffset = *reinterpret_cast<const be<uint32_t>*>(base + container + shaderOffset);
            GpuCP::RegisterShaderMicrocode((address & 0x1FFFFFFF) + physicalOffset, base + container, function[1] + function[2]);
            return;
        }
    }
    LOGF_WARNING("[ShaderCache] microcode copy of container 0x{:08X} not found in shader object 0x{:08X}", container, object);
}

// NOTE(GTAIV): Do NOT hook the game's Present wrapper directly to Video::Present.
// GTA IV's Present wrapper (sub_829D5388) calls the VdSwap import; we already hook
// VdSwap in kernel/imports.cpp, which is the correct point to drive the host present.

// =============================================================================
// Keeping them here for reference but they should not be active.
// =============================================================================


int GetType(GuestResource* resource)
{
    if (resource->type == ResourceType::Texture) return 3;
    if (resource->type == ResourceType::VolumeTexture) return 17;
    if (resource->type == ResourceType::ArrayTexture) return 19;

    LOGF_WARNING("unknown resource type {:d}!", (int32_t)resource->type);
    __builtin_trap();
    return 0;
}


// Game asks about the size of surface to check if it needs to be tiled.
// Because EDRAM has only 10MB, if size is more than 1024, then it enables tiling.
// We return 0 to always disable tiling.
int SurfaceSize(uint32_t width, uint32_t height, uint32_t format, uint32_t multisampleLevel)
{
    return 0;
}



struct Rect
{
    be<uint32_t> x1;
    be<uint32_t> y1;
    be<uint32_t> x2;
    be<uint32_t> y2;
};

struct RESOLVE_PARAMS
{
    be<uint32_t> format;
    be<uint32_t> unk;
    be<uint32_t> format2;
};

int D3DDevice_BeginTiling(GuestDevice* device, uint32_t flags, uint32_t count, Rect* pTileRects, be<float>* pClearColor, float clearZ, uint32_t clearStencil)
{
    Clear(device, 0x3F, 0, pClearColor, clearZ, clearStencil);

    return 0;
}


int D3DDevice_EndTiling(GuestDevice* device, uint32_t flags, Rect* pResolveRects, GuestTexture* pDestTexture, be<float>* pClearColor, float clearZ, uint32_t clearStencil, RESOLVE_PARAMS* resolveParams)
{
    if (pDestTexture)
    {
        StretchRect(device, flags, 0, pDestTexture, 0, 0, 0);
    }

    return 0;
}


int D3DDevice_BeginShaderConstantF4(GuestDevice* device, uint32_t isPixelShader, uint32_t startRegister, be<uint32_t>* cachedConstantData, be<uint32_t>* writeCombinedConstantData, uint32_t vectorCount)
{
    uint32_t* constants;
    be<uint64_t>* dirtyFlags;

    if (isPixelShader)
    {
        constants = &device->pixelShaderFloatConstants[startRegister * 4];
        dirtyFlags = &device->dirtyFlags[1];
    }
    else
    {
        constants = &device->vertexShaderFloatConstants[startRegister * 4];
        dirtyFlags = &device->dirtyFlags[0];
    }

    const uint32_t addr = g_memory.MapVirtual(constants);
    *cachedConstantData = addr;
    *writeCombinedConstantData = addr;

    const uint32_t startBit = startRegister >> 2;
    const uint32_t endBit = (startRegister + vectorCount - 1) >> 2;
    const uint64_t dirtyFlag = ~0ull << startBit >> startBit >> (63 - endBit) << (63 - endBit);
    *dirtyFlags = dirtyFlags->get() | dirtyFlag;

    return 0;
}


#include <kernel/guest_time.h>
#include "xenos_bridge.inl"
