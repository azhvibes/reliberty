// Xenos command stream -> video.cpp renderer bridge. Included at the end of video.cpp so it can use
// the renderer's internals.
//
// GTA IV's own Direct3D runs unmodified and builds PM4 command buffers. The command processor
// (command_processor.cpp) executes them and calls in here for every draw, resolve and swap. This
// file turns the Xenos register state into the same render commands the D3D-level hooks of the
// other recomps produce: render targets are host surfaces keyed by their EDRAM placement, resolves
// alias host textures keyed by their destination address, shaders come from the recompiled cache,
// and vertex layouts are rebuilt from the vertex fetch instructions D3D patched into the microcode.

// Set by the L3+R3 capture (kernel/xam.cpp) while it runs: extra debug copies are made.
std::atomic<bool> g_xenosCaptureActive{ false };

// The render camera for the streaming trace (patches/gta4_streaming_trace.cpp).
float g_streamTraceCamera[3]{};

namespace XenosBridge
{
    // Registers live in guest memory at 0x7FC80000 (big endian), written by the command processor.
    static uint32_t Reg(uint32_t index)
    {
        return ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.base + 0x7FC80000 + index * 4));
    }

    // Internal resolution scale ([Video] ResolutionScale, 1-4, read once): every host image of
    // EDRAM data (surfaces, resolve textures and the textures derived from them) is this many
    // times larger than the guest's. Guest logic keeps guest sizes (GuestBaseTexture::width and
    // height); render-thread commands multiply rectangles, boxes and viewports by the image's scale.
    // Internal resolution scale: 1 (1280x720), 1.5 (1920x1080), 2 (2560x1440) or 3 (3840x2160).
    static float g_resolutionScale = 0.0f;
    static float SnapResolutionScale(float value)
    {
        static constexpr float kScales[] = { 1.0f, 1.5f, 2.0f, 3.0f };
        float best = 1.0f;
        for (float candidate : kScales)
            if (std::fabs(candidate - value) < std::fabs(best - value))
                best = candidate;
        return best;
    }
    static float ResolutionScale()
    {
        if (g_resolutionScale == 0.0f)
            g_resolutionScale = SnapResolutionScale(Config::ResolutionScale);
        return g_resolutionScale;
    }
    // Host size of a guest size: rounded up, so fractional scales cover the whole guest area.
    static uint32_t ScaledSize(uint32_t value, float scale)
    {
        return uint32_t(std::ceil(float(value) * scale - 0.001f));
    }
    // Host rectangle of a guest one: edges rounded outwards.
    static RenderRect ScaleRect(const RenderRect& rect, float scale)
    {
        return RenderRect(int32_t(std::floor(rect.left * scale + 0.001f)), int32_t(std::floor(rect.top * scale + 0.001f)),
            int32_t(std::ceil(rect.right * scale - 0.001f)), int32_t(std::ceil(rect.bottom * scale - 0.001f)));
    }
    // Scissor of a draw that gets the D3D9 half-pixel offset (+1/2 host pixel in x). That offset
    // moves a quad on this rectangle to the right, so its left edge is at left*scale + 1/2.
    // ScaleRect's outward floor keeps the host pixel just left of that edge whenever left*scale
    // is not an integer. Geometry clipped to the scissor still paints it: at 1.5x the radar
    // viewport starts at guest x 61 (61*1.5 = 91.5), and pixel 91 is a vertical line of the map
    // just outside the minimap. The first pixel the shifted quad covers is ceil(left*scale).
    // Integer scales are unchanged. Without the offset, the outward rect stays.
    static RenderRect ScaleScissor(const RenderRect& rect, float scale, bool halfPixelX)
    {
        RenderRect scaled = ScaleRect(rect, scale);
        if (halfPixelX)
        {
            const int32_t left = int32_t(std::ceil(rect.left * scale - 0.001f));
            if (left < scaled.right)
                scaled.left = left;
        }
        return scaled;
    }

    static float RegF(uint32_t index)
    {
        uint32_t value = Reg(index);
        float result;
        memcpy(&result, &value, sizeof(result));
        return result;
    }

    enum : uint32_t
    {
        RB_SURFACE_INFO = 0x2000,
        RB_COLOR_INFO = 0x2001,
        RB_DEPTH_INFO = 0x2002,
        PA_SC_WINDOW_OFFSET = 0x2080,
        PA_SC_WINDOW_SCISSOR_TL = 0x2081,
        PA_SC_WINDOW_SCISSOR_BR = 0x2082,
        RB_COLOR_MASK = 0x2104,
        RB_STENCILREFMASK_BF = 0x210C, // back faces of two-sided stencil
        RB_STENCILREFMASK = 0x210D,    // front faces / one-sided (G-buffer material IDs are written with it)
        RB_ALPHA_REF = 0x210E,
        PA_CL_VPORT_XSCALE = 0x210F,
        PA_CL_VPORT_XOFFSET = 0x2110,
        PA_CL_VPORT_YSCALE = 0x2111,
        PA_CL_VPORT_YOFFSET = 0x2112,
        PA_CL_VPORT_ZSCALE = 0x2113,
        PA_CL_VPORT_ZOFFSET = 0x2114,
        RB_DEPTHCONTROL = 0x2200,
        RB_BLENDCONTROL0 = 0x2201,
        PA_SU_VTX_CNTL = 0x2302, // bit 0 pix_center: 0 = D3D9 (pixel centers at .0), 1 = OpenGL (.5)
        RB_COLORCONTROL = 0x2202,
        PA_CL_CLIP_CNTL = 0x2204,
        PA_SU_SC_MODE_CNTL = 0x2205,
        PA_CL_VTE_CNTL = 0x2206,
        RB_MODECONTROL = 0x2208,
        PA_CL_UCP_0_X = 0x2388, // user clip plane i: 0x2388 + 4i .. +3 (x y z w)
        RB_COPY_CONTROL = 0x2318,
        RB_COPY_DEST_BASE = 0x2319,
        RB_COPY_DEST_PITCH = 0x231A,
        RB_COPY_DEST_INFO = 0x231B,
        RB_DEPTH_CLEAR = 0x231D,
        RB_COLOR_CLEAR = 0x231E,
        SHADER_CONSTANT_ALU = 0x4000,
        SHADER_CONSTANT_FETCH = 0x4800,
        SHADER_CONSTANT_BOOL = 0x4900,
    };

    static GuestDevice* g_device;
    static const bool g_debug = Debug::Get("XENOS_DEBUG") != nullptr;
    static const bool g_debugNoTextures = Debug::Get("XENOS_NO_TEXTURES") != nullptr;
    static std::unordered_map<uint64_t, GuestSurface*> g_surfaces;
    // The MSAA mode each surface was last bound for drawing with: decides a pending twin clear's
    // rows when a resolve or swap flushes it before the twin is drawn again (the loading screen
    // clears its 1x frontbuffer through a 640x360 4x view, then resolves without drawing: the
    // whole frame, not its top half).
    static std::unordered_map<GuestSurface*, int32_t> g_surfaceDrawMsaa;

    // EDRAM aliasing bookkeeping (see ResolveDepthAliasing): order of writes to host surfaces.
    // RELIBERTY_XENOS_TRACE_FRAMES=<first>-<last>: log EDRAM aliasing, clear and restore events.
    static bool TraceFrame();
    static bool g_traceThisFrame = false; // one frame, set from the live `trace` file
    static uint64_t g_writeSerial = 0;
    static std::unordered_map<GuestSurface*, uint64_t> g_surfaceWrites;
    static std::atomic<uint32_t> g_colorToDepthConversions{ 0 };

    struct RestoreDepthArgs
    {
        GuestTexture* texture;
        GuestSurface* depth;
    };

    static std::atomic<uint32_t> g_depthRestores{ 0 };
    static std::atomic<uint32_t> g_downsampleResolves{ 0 };

    struct ColorToDepthArgs
    {
        GuestSurface* color;
        GuestSurface* depth;
    };

    // 8888 color surfaces whose last write was GTA IV's depth restore (a depth resolve texture
    // sampled as k_8_8_8_8 and drawn into the depth buffer's EDRAM): the texture to restore from.
    static std::unordered_map<GuestSurface*, GuestTexture*> g_pendingDepthRestores;

    static void NoteSurfaceWrite(GuestSurface* surface)
    {
        if (surface != nullptr)
        {
            g_surfaceWrites[surface] = ++g_writeSerial;
            g_pendingDepthRestores.erase(surface);
        }
    }

    // Color surfaces whose last draw had a user clip plane: planar reflections (mirrors, issue #28),
    // resolved at guest resolution (see GetResolveTexture).
    static std::unordered_set<GuestSurface*> g_clipPlaneSurfaces;
    // Color surfaces whose last draw was a reduction pass (an image no larger than the
    // guest-resolution resolve it samples: the post-processing downsamples, blurs and luminance
    // steps), resolved at guest resolution too (see GetResolveTexture, issue #14).
    static std::unordered_set<GuestSurface*> g_reductionSurfaces;
    // The guest-resolution textures of those resolves and of the downsamples: what a reduction
    // pass samples. Other guest-resolution resolves (reflections) do not start a chain.
    static std::unordered_set<GuestTexture*> g_reductionTextures;

    static uint64_t LastSurfaceWrite(GuestSurface* surface)
    {
        auto it = g_surfaceWrites.find(surface);
        return it != g_surfaceWrites.end() ? it->second : 0;
    }
    static std::unordered_map<uint64_t, GuestTexture*> g_resolveTextures; // (dest, size, format)
    static std::unordered_map<const uint8_t*, GuestShader*> g_shaders;
    static std::unordered_map<uint32_t, GuestSurface*> g_resolveSources; // destination -> surface
    static GuestSurface* g_boundColor;
    static GuestSurface* g_boundDepth;
    static std::atomic<uint32_t> g_draws{ 0 };
    static std::atomic<uint32_t> g_skippedDraws{ 0 };
    static std::atomic<uint32_t> g_skipNoShader{ 0 }, g_skipLayout{ 0 }, g_skipStream{ 0 }, g_skipRect{ 0 }, g_skipInternal{ 0 },
        g_skipInternalVsOnly{ 0 }, g_skipInternalPsOnly{ 0 }, g_nullPixelShaderDraws{ 0 }, g_depthOnlyNoPs{ 0 }, g_depthOnlyDraws{ 0 }, g_depthOnlySmall{ 0 };
    static std::atomic<uint64_t> g_depthOnlyIndices{ 0 };

    static RenderFormat ConvertColorFormat(uint32_t format)
    {
        switch (format)
        {
        case 0: // k_8_8_8_8
        case 1: // k_8_8_8_8_GAMMA
            return RenderFormat::R8G8B8A8_UNORM;
        case 2: // k_2_10_10_10
        case 10: // k_2_10_10_10_AS_10_10_10_10
            return RenderFormat::R16G16B16A16_UNORM;
        case 4: // k_16_16
            return RenderFormat::R16G16_SNORM;
        case 5: // k_16_16_16_16
            return RenderFormat::R16G16B16A16_SNORM;
        case 6: // k_16_16_FLOAT
            return RenderFormat::R16G16_FLOAT;
        case 14: // k_32_FLOAT
            return RenderFormat::R32_FLOAT;
        case 15: // k_32_32_FLOAT
            return RenderFormat::R32G32_FLOAT;
        default: // 3/12 k_2_10_10_10_FLOAT(_AS_16_16_16_16), 7 k_16_16_16_16_FLOAT
            return RenderFormat::R16G16B16A16_FLOAT;
        }
    }

    static GuestSurface* CreateHostSurface(uint32_t width, uint32_t height, RenderFormat format, uint32_t guestFormat, float scale)
    {
        RenderTextureDesc desc;
        desc.dimension = RenderTextureDimension::TEXTURE_2D;
        desc.width = ScaledSize(width, scale);
        desc.height = ScaledSize(height, scale);
        desc.depth = 1;
        desc.mipLevels = 1;
        desc.arraySize = 1;
        desc.multisampling.sampleCount = RenderSampleCount::COUNT_1;
        desc.format = format;
        desc.flags = RenderFormatIsDepth(format) ? RenderTextureFlag::DEPTH_TARGET : RenderTextureFlag::RENDER_TARGET;

        auto surface = g_userHeap.AllocPhysical<GuestSurface>(RenderFormatIsDepth(format) ? ResourceType::DepthStencil : ResourceType::RenderTarget);
        surface->textureHolder = ::g_device->createTexture(desc);
        surface->texture = surface->textureHolder.get();
        surface->width = width;
        surface->height = height;
        surface->scale = scale;
        surface->format = format;
        surface->guestFormat = guestFormat;
        surface->sampleCount = desc.multisampling.sampleCount;

        RenderTextureViewDesc viewDesc;
        viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
        viewDesc.format = format;
        viewDesc.mipLevels = 1;
        surface->textureView = surface->textureHolder->createTextureView(viewDesc);
        surface->descriptorIndex = g_textureDescriptorAllocator.allocate();
        g_textureDescriptorSet->setTexture(surface->descriptorIndex, surface->textureHolder.get(), RenderTextureLayout::SHADER_READ, surface->textureView.get());
        surface->AddRef();
        return surface;
    }

    // Host surfaces stand in for EDRAM: one per (EDRAM base, format, pitch). Predicated tiles all
    // render into the same full-size surface at their screen position.
    static uint32_t SurfaceHeight(uint32_t pitch)
    {
        // Square, like EDRAM itself has no height: GTA IV renders its shadow map as a 1280x1280
        // depth target at the screen's pitch, so 1280-pitch surfaces can't stop at 720 rows.
        // RELIBERTY_XENOS_SCREEN_HEIGHT_1280=1 restores the old 720-row surfaces.
        static const bool s_screenHeight = Debug::Get("XENOS_SCREEN_HEIGHT_1280") != nullptr;
        return pitch == 1280 && s_screenHeight ? 720 : pitch;
    }

    static uint64_t ColorSurfaceKey(uint32_t index, uint32_t pitch)
    {
        static constexpr uint32_t infoRegisters[4] = { RB_COLOR_INFO, 0x2003, 0x2004, 0x2005 };
        const uint32_t info = Reg(infoRegisters[index & 3]);
        const uint32_t format = (info >> 16) & 0xF;
        // Formats that are different views of the same EDRAM data share a surface.
        uint32_t formatGroup = format;
        switch (format)
        {
        case 1: formatGroup = 0; break;   // k_8_8_8_8_GAMMA -> k_8_8_8_8
        case 10: formatGroup = 2; break;  // k_2_10_10_10_AS_10_10_10_10 -> k_2_10_10_10
        case 12: formatGroup = 3; break;  // k_2_10_10_10_FLOAT_AS_16_16_16_16 -> k_2_10_10_10_FLOAT
        }
        return (uint64_t(info & 0xFFF) << 32) | (uint64_t(formatGroup) << 16) | pitch;
    }

    static GuestSurface* GetColorSurface(uint32_t index = 0)
    {
        static constexpr uint32_t infoRegisters[4] = { RB_COLOR_INFO, 0x2003, 0x2004, 0x2005 };
        const uint32_t pitch = Reg(RB_SURFACE_INFO) & 0x3FFF;
        const uint32_t info = Reg(infoRegisters[index & 3]);
        const uint32_t format = (info >> 16) & 0xF;
        if (pitch == 0)
            return nullptr;
        const uint64_t key = ColorSurfaceKey(index, pitch);
        auto& surface = g_surfaces[key];
        if (surface == nullptr)
        {
            surface = CreateHostSurface(pitch, SurfaceHeight(pitch), ConvertColorFormat(format), format, ResolutionScale());
            LOGF_IMPL(Utility, "Xenos", "color surface edram=0x{:X} format={} {}x{}", info & 0xFFF, format, pitch, SurfaceHeight(pitch));
        }
        return surface;
    }

    static uint64_t DepthSurfaceKey()
    {
        return (1ull << 63) | (uint64_t(Reg(RB_DEPTH_INFO) & 0xFFF) << 32) | (Reg(RB_SURFACE_INFO) & 0x3FFF);
    }

    static GuestSurface* GetDepthSurface()
    {
        const uint32_t pitch = Reg(RB_SURFACE_INFO) & 0x3FFF;
        const uint32_t info = Reg(RB_DEPTH_INFO);
        if (pitch == 0)
            return nullptr;
        const uint64_t key = DepthSurfaceKey();
        auto& surface = g_surfaces[key];
        if (surface == nullptr)
        {
            surface = CreateHostSurface(pitch, SurfaceHeight(pitch), RenderFormat::D32_FLOAT_S8_UINT, (info >> 16) & 1, ResolutionScale());
            LOGF_IMPL(Utility, "Xenos", "depth surface edram=0x{:X} {}x{}", info & 0xFFF, pitch, SurfaceHeight(pitch));
        }
        return surface;
    }

    // Sun shadow map resolution (issue #48): the scene's resolution scale, at most 2x. The game
    // draws its sun shadow map as a 1280x1280 depth target at the screen's pitch. Kept at guest
    // size (issue #3) far shadow edges stayed chunky at 4K; at the scene's 3x the caster pass cost
    // 3-5 ms. A map finer than the guest gets g_ShadowBias (the guest texel was part of the sun
    // compare's margin, issue #3). RELIBERTY_XENOS_SHADOW_MAP_SCALE=<scale> overrides it for A/B
    // (1: the guest map, 0: the scene's scale).
    static float ShadowMapScale()
    {
        static const float s_override = []
        {
            const char* v = Debug::Get("XENOS_SHADOW_MAP_SCALE");
            return v != nullptr ? std::clamp(float(atof(v)), 0.0f, 4.0f) : -1.0f;
        }();
        if (s_override >= 1.0f)
            return s_override;
        if (s_override == 0.0f)
            return ResolutionScale();
        return std::min(ResolutionScale(), 2.0f);
    }

    // The shadow depth is also the scene depth (one EDRAM surface, the G-buffer's), so a map scale
    // other than the scene's draws the sun shadow pass into stand-in surfaces at the map's scale.
    static bool ShadowSeparate()
    {
        return std::fabs(ShadowMapScale() - ResolutionScale()) > 0.01f;
    }

    // The sun shadow pass, in the order the game draws it: the clear of the whole square depth
    // starts it (Casters: the sector markings and the casters, depth-only draws and colour draws
    // with a zero mask, e.g. tree crown cards, cut-outs and vehicles); its depth resolve starts the
    // conversion pass (shadowsmartblit/10 into the R32F map), and the colour resolve of that map
    // ends it until the swap. Draws on the square map viewport during the pass go to the
    // stand-ins. Deciding per draw by state missed the colour-mode casters (issue #48).
    enum class SunShadowPass { None, Casters, Conversion, Done };
    static SunShadowPass g_sunShadowPass = SunShadowPass::None;
    static GuestSurface* g_sunShadowDepth = nullptr; // the scene depth surface the pass cleared
    static std::unordered_map<GuestSurface*, GuestSurface*> g_shadowTargets; // scene surface -> stand-in
    // Set for the BindSurfaces call of a shadow draw, then cleared. The render thread's binding
    // stays on the stand-in, and the next scene draw sees a different surface and rebinds.
    static GuestSurface* g_bindColorOverride = nullptr;
    static GuestSurface* g_bindDepthOverride = nullptr;

    static GuestSurface* ShadowTarget(GuestSurface* scene)
    {
        auto& target = g_shadowTargets[scene];
        if (target == nullptr)
        {
            target = CreateHostSurface(scene->width, scene->height, scene->format, scene->guestFormat, ShadowMapScale());
            LOGF_IMPL(Utility, "Xenos", "sun shadow stand-in {}x{} format {} at scale {} (scene {})", scene->width, scene->height,
                int(scene->format), ShadowMapScale(), ResolutionScale());
        }
        return target;
    }

    static bool SunShadowSurface(GuestSurface* surface)
    {
        return surface != nullptr && surface->width == 1280 && surface->height == 1280;
    }

    // The whole square shadow map (a clear, including the 640x640 4x view doubled onto it, or a
    // resolve). Tile and phone clears are smaller than the surface, scene resolves are 1280x720.
    static bool IsFullShadowRect(GuestSurface* surface, const RenderRect& rect)
    {
        return SunShadowSurface(surface) && rect.right - rect.left >= 1278 && rect.bottom - rect.top >= 1278;
    }

    // A depth clear: a full one starts the sun shadow pass, and during the pass it clears the
    // stand-in. Returns the surface to clear.
    static GuestSurface* SunShadowClear(GuestSurface* depth, const RenderRect& rect)
    {
        if (!IsFullShadowRect(depth, rect) || g_sunShadowPass == SunShadowPass::Done)
            return depth;
        if (g_sunShadowPass == SunShadowPass::None)
        {
            g_sunShadowPass = SunShadowPass::Casters;
            g_sunShadowDepth = depth;
        }
        return depth == g_sunShadowDepth && ShadowSeparate() ? ShadowTarget(depth) : depth;
    }

    static void BindColorSurface(GuestSurface* colorSurface)
    {
        if (colorSurface != g_boundColor)
        {
            RenderCommand cmd;
            cmd.type = RenderCommandType::SetRenderTarget;
            cmd.setRenderTarget.renderTarget = colorSurface;
            g_renderQueue.enqueue(cmd);
            g_boundColor = colorSurface;
        }
    }

    static void FlushTwinClears(int32_t msaa, GuestSurface* a = nullptr, GuestSurface* b = nullptr);

    static void BindSurfaces(bool color, bool depth)
    {
        GuestSurface* colorScene = color ? GetColorSurface() : nullptr;
        GuestSurface* depthScene = depth ? GetDepthSurface() : nullptr;
        GuestSurface* colorSurface = g_bindColorOverride != nullptr ? g_bindColorOverride : colorScene;
        GuestSurface* depthSurface = g_bindDepthOverride != nullptr ? g_bindDepthOverride : depthScene;
        const int32_t msaa = int32_t((Reg(RB_SURFACE_INFO) >> 16) & 3);
        // Twin clears were recorded against the scene surfaces. The shadow stand-in is bound
        // below; the clear itself is retargeted in FlushTwinClears.
        FlushTwinClears(msaa, colorScene, depthScene);
        if (colorScene != nullptr)
            g_surfaceDrawMsaa[colorScene] = msaa;
        if (depthScene != nullptr)
            g_surfaceDrawMsaa[depthScene] = msaa;

        if (colorSurface != g_boundColor)
        {
            RenderCommand cmd;
            cmd.type = RenderCommandType::SetRenderTarget;
            cmd.setRenderTarget.renderTarget = colorSurface;
            g_renderQueue.enqueue(cmd);
            g_boundColor = colorSurface;

            // Debug: clear a surface to gray the first time it is bound (RELIBERTY_XENOS_DEBUG).
            static std::unordered_set<GuestSurface*> s_cleared;
            if (colorSurface != nullptr && g_debug && s_cleared.insert(colorSurface).second)
            {
                RenderCommand clear;
                clear.type = RenderCommandType::Clear;
                clear.clear.flags = D3DCLEAR_TARGET;
                clear.clear.color[0] = clear.clear.color[1] = clear.clear.color[2] = 0.25f;
                clear.clear.color[3] = 1.0f;
                clear.clear.z = 1.0f;
                clear.clear.stencil = 0;
                g_renderQueue.enqueue(clear);
            }
        }
        if (depthSurface != g_boundDepth)
        {
            RenderCommand cmd;
            cmd.type = RenderCommandType::SetDepthStencilSurface;
            cmd.setDepthStencilSurface.depthStencil = depthSurface;
            g_renderQueue.enqueue(cmd);
            g_boundDepth = depthSurface;
        }
    }

    static GuestShader* GetShader(const uint8_t* container, ResourceType type)
    {
        auto& shader = g_shaders[container];
        if (shader == nullptr)
            shader = CreateShader(reinterpret_cast<const be<uint32_t>*>(container), type);
        return shader;
    }

    // ---------------------------------------------------------------------------------------
    // Vertex input: the container lists one element (usage + vfetch instruction address) per
    // input; the patched microcode copy holds the real fetch constant, stride, offset and format.
    // ---------------------------------------------------------------------------------------
    struct VertexStream
    {
        uint32_t fetchConstant;
        uint32_t stride; // bytes
    };

    // Stream of the constant inputs (fetches the XDK turned into constants), see GetVertexLayout.
    static constexpr uint32_t kConstantFetch = 0xFFFFFFFF;

    struct VertexLayout
    {
        GuestVertexDeclaration* declaration = nullptr;
        VertexStream streams[16]{};
        uint32_t streamCount = 0;
        uint32_t constantWords[16 * 4]{}; // big endian float4 per constant input (kConstantFetch stream, stride 0)
        uint32_t constantCount = 0;
        mutable bool dataLogged = false;
    };

    static std::unordered_map<uint64_t, VertexLayout> g_vertexLayouts;

    static uint32_t DeclTypeFor(uint32_t format, bool isSigned, bool isInteger, bool swizzleChanged)
    {
        switch (format)
        {
        case 6: // k_8_8_8_8
            if (isInteger)
                return D3DDECLTYPE_UBYTE4;
            return swizzleChanged ? D3DDECLTYPE_D3DCOLOR : D3DDECLTYPE_UBYTE4N;
        case 7: // k_2_10_10_10: no host vertex format, converted per draw (see ConvertDec3N)
            return XENOS_DECLTYPE_DEC3N_AS_BYTE4N;
        case 25: // k_16_16
            if (isInteger)
                return D3DDECLTYPE_SHORT2;
            return isSigned ? D3DDECLTYPE_SHORT2N : D3DDECLTYPE_USHORT2N;
        case 26: // k_16_16_16_16
            if (isInteger)
                return D3DDECLTYPE_SHORT4;
            return isSigned ? D3DDECLTYPE_SHORT4N : D3DDECLTYPE_USHORT4N;
        case 31: return D3DDECLTYPE_FLOAT16_2;
        case 32: return D3DDECLTYPE_FLOAT16_4;
        case 33: return D3DDECLTYPE_UINT1;
        case 36: return D3DDECLTYPE_FLOAT1;
        case 37: return D3DDECLTYPE_FLOAT2;
        case 38: return D3DDECLTYPE_FLOAT4;
        case 57: return D3DDECLTYPE_FLOAT3;
        default: return 0;
        }
    }

    // RELIBERTY_XENOS_NO_CONSTANT_FETCHES=1, or while <debug dir>/no_constant_fetches exists: read the
    // vertex data for fetches the XDK made constant (old behaviour, for A/B tests).
    static bool g_noConstantFetches = Debug::Get("XENOS_NO_CONSTANT_FETCHES") != nullptr;

    static const VertexLayout* GetVertexLayout(const uint8_t* container, uint32_t microcodeAddress)
    {
        const uint8_t* base = g_memory.base;
        const auto* containerWords = reinterpret_cast<const be<uint32_t>*>(container);
        const uint32_t virtualSize = containerWords[1];
        const uint32_t shaderOffset = containerWords[6];
        const auto* shader = reinterpret_cast<const be<uint32_t>*>(container + shaderOffset);
        const uint32_t physicalOffset = shader[0];
        // VertexShader: Shader (6 dwords), field18, vertexElementCount, field20, elements...
        const uint32_t field18 = shader[6];
        const uint32_t elementCount = shader[7];
        const be<uint32_t>* elements = shader + 9 + field18;

        const auto* original = reinterpret_cast<const be<uint32_t>*>(container + virtualSize + physicalOffset);
        const auto* patched = reinterpret_cast<const be<uint32_t>*>(base + GpuCP::GpuToGuest(microcodeAddress)); // IM_LOAD address = code start

        // Key on the patched fetch instructions (they change with the bound vertex declaration).
        uint32_t keyWords[3 + 3 * 32];
        uint32_t keyCount = 0;
        memcpy(keyWords, &container, sizeof(container));
        keyCount = 2;
        keyWords[keyCount++] = g_noConstantFetches ? 1 : 0;
        for (uint32_t i = 0; i < elementCount && i < 32; i++)
        {
            const uint32_t address = elements[i] & 0xFFF;
            for (uint32_t j = 0; j < 3; j++)
                keyWords[keyCount++] = patched[address * 3 + j];
        }
        const uint64_t key = XXH3_64bits(keyWords, keyCount * sizeof(uint32_t));

        auto [it, inserted] = g_vertexLayouts.try_emplace(key);
        VertexLayout& layout = it->second;
        if (!inserted)
            return layout.declaration != nullptr ? &layout : nullptr;

        GuestVertexElement declElements[33]{};
        uint32_t count = 0;

        // The XDK binds a shader to a vertex declaration by rewriting its vertex fetches, and it
        // reorders them on the way (fetches of one stream are grouped so mini fetches can follow
        // their full fetch). Instructions move whole, destination register included, so a patched
        // fetch belongs to the element whose original fetch writes the same register, not to the
        // element at the same address. Mini fetches take the stream and stride of the preceding
        // full fetch in the patched program order. Two inputs can share a register with different
        // write masks (gta_vehicle_vehglass: TEXCOORD0 -> r7.xy, TEXCOORD1 -> r7.zw), so the
        // components a fetch writes (destination selects other than 7) are part of the match.
        struct PatchedFetch { uint32_t w0, w1, w2, constant, stride; };
        const auto writeMask = [](uint32_t w1)
        {
            uint32_t mask = 0;
            for (uint32_t c = 0; c < 4; c++)
                if (((w1 >> (3 * c)) & 7) != 7)
                    mask |= 1u << c;
            return mask;
        };
        PatchedFetch patchedFetches[32];
        uint32_t patchedCount = 0;
        {
            uint32_t addresses[32];
            uint32_t addressCount = 0;
            for (uint32_t i = 0; i < elementCount && addressCount < 32; i++)
                addresses[addressCount++] = elements[i] & 0xFFF;
            std::sort(addresses, addresses + addressCount);
            uint32_t lastConstant = 0, lastStride = 0;
            for (uint32_t i = 0; i < addressCount; i++)
            {
                auto& fetch = patchedFetches[i];
                fetch.w0 = patched[addresses[i] * 3];
                fetch.w1 = patched[addresses[i] * 3 + 1];
                fetch.w2 = patched[addresses[i] * 3 + 2];
                fetch.constant = ((fetch.w0 >> 20) & 0x1F) * 3 + ((fetch.w0 >> 25) & 0x3);
                fetch.stride = (fetch.w2 & 0xFF) * 4;
                if ((fetch.w1 >> 30) & 1) // mini fetch
                {
                    fetch.constant = lastConstant;
                    fetch.stride = lastStride;
                }
                else
                {
                    lastConstant = fetch.constant;
                    lastStride = fetch.stride;
                }
                patchedCount = i + 1;
            }
        }
        const auto findFetch = [&](uint32_t originalW0, uint32_t originalW1)
        {
            const uint32_t reg = (originalW0 >> 12) & 0x3F, mask = writeMask(originalW1);
            int32_t any = -1;
            for (uint32_t i = 0; i < patchedCount; i++)
            {
                if (((patchedFetches[i].w0 >> 12) & 0x3F) != reg)
                    continue;
                if (writeMask(patchedFetches[i].w1) == mask)
                    return int32_t(i);
                if (any < 0)
                    any = int32_t(i);
            }
            return any;
        };

        for (uint32_t i = 0; i < elementCount && count < 32; i++)
        {
            const uint32_t element = elements[i];
            const uint32_t address = element & 0xFFF;
            const uint32_t usage = (element >> 12) & 0xF;
            const uint32_t usageIndex = (element >> 16) & 0xF;

            const uint32_t originalW0 = original[address * 3];
            const uint32_t originalW1 = original[address * 3 + 1];
            const int32_t fetchIndex = findFetch(originalW0, originalW1);
            // RELIBERTY_XENOS_DUMP_FETCHES=<shader name part>: original and patched fetch words.
            static const char* s_dumpFetches = Debug::Get("XENOS_DUMP_FETCHES");
            if (s_dumpFetches != nullptr)
            {
                GuestShader* dumpShader = GetShader(container, ResourceType::VertexShader);
                if (dumpShader && dumpShader->shaderCacheEntry && strstr(dumpShader->shaderCacheEntry->filename, s_dumpFetches))
                {
                    std::string patchedText;
                    for (uint32_t k = 0; k < patchedCount; k++)
                        patchedText += fmt::format(" [{:08X} {:08X} {:08X}]", patchedFetches[k].w0, patchedFetches[k].w1, patchedFetches[k].w2);
                    LOGF_IMPL(Utility, "Xenos", "fetch dump {} element {} usage {} index {} address {} original {:08X} {:08X} {:08X} -> fetch {}{}",
                        dumpShader->shaderCacheEntry->filename, i, usage, usageIndex, address, originalW0, originalW1, uint32_t(original[address * 3 + 2]),
                        fetchIndex, i == 0 ? " patched:" + patchedText : std::string());
                }
            }
            if (fetchIndex < 0)
            {
                LOGF_WARNING("[Xenos] no patched vertex fetch writes r{} (element {})", (originalW0 >> 12) & 0x3F, i);
                return nullptr;
            }
            const PatchedFetch& fetch = patchedFetches[fetchIndex];
            const uint32_t w1 = fetch.w1, w2 = fetch.w2;
            const uint32_t constant = fetch.constant;
            const uint32_t stride = fetch.stride;
            const int32_t offset = int32_t(w2 << 1) >> 9; // bits 8..30, signed, in dwords
            const uint32_t format = (w1 >> 16) & 0x3F;
            const bool isSigned = (w1 >> 12) & 1;
            const bool isInteger = (w1 >> 13) & 1;
            const bool swizzleChanged = (w1 & 0xFFF) != (originalW1 & 0xFFF);

            // An input the bound vertex declaration doesn't provide: the XDK patches its fetch so
            // every destination component selects a constant (4 = 0.0, 5 = 1.0), and nothing is read
            // from memory (e.g. BLENDWEIGHT / BLENDINDICES = (0, 0, 0, 1) for rigid meshes drawn with
            // a skinned shader). Reading the vertex data anyway gives garbage: random bone indices
            // and weights fling those meshes across the shadow map. The recompiled shader applies
            // the original fetch swizzle to its input, so feed the vector that this swizzle turns
            // into the constants, from a stride-0 stream.
            {
                const uint32_t patchedSwizzle = w1 & 0xFFF, originalSwizzle = originalW1 & 0xFFF;
                bool allConstant = !g_noConstantFetches;
                for (uint32_t c = 0; c < 4; c++)
                {
                    const uint32_t select = (patchedSwizzle >> (3 * c)) & 7;
                    allConstant &= select == 4 || select == 5;
                }
                if (allConstant)
                {
                    float value[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                    for (uint32_t c = 0; c < 4; c++)
                    {
                        const uint32_t from = (originalSwizzle >> (3 * c)) & 7;
                        if (from < 4)
                            value[from] = ((patchedSwizzle >> (3 * c)) & 7) == 5 ? 1.0f : 0.0f;
                    }
                    uint32_t constantStream = 0;
                    while (constantStream < layout.streamCount && layout.streams[constantStream].fetchConstant != kConstantFetch)
                        ++constantStream;
                    if (constantStream == layout.streamCount)
                    {
                        if (layout.streamCount == 16)
                            return nullptr;
                        layout.streams[layout.streamCount++] = { kConstantFetch, 0 };
                    }
                    if (layout.constantCount == 16)
                        return nullptr;
                    const uint32_t k = layout.constantCount++;
                    for (uint32_t c = 0; c < 4; c++)
                        layout.constantWords[k * 4 + c] = ByteSwap(std::bit_cast<uint32_t>(value[c]));
                    static std::unordered_set<uint64_t> s_seenConstant;
                    if (s_seenConstant.insert(uint64_t(uintptr_t(container)) ^ (uint64_t(usage | (usageIndex << 4) | (patchedSwizzle << 8)) << 40)).second && s_seenConstant.size() < 300)
                    {
                        GuestShader* shader = GetShader(container, ResourceType::VertexShader);
                        LOGF_IMPL(Utility, "Xenos", "constant vertex input usage {} index {} of {}: patched swizzle 0x{:03X} (original 0x{:03X}) -> ({} {} {} {})",
                            usage, usageIndex, shader && shader->shaderCacheEntry ? shader->shaderCacheEntry->filename : "?",
                            patchedSwizzle, originalSwizzle, value[0], value[1], value[2], value[3]);
                    }
                    auto& e = declElements[count++];
                    e.stream = constantStream;
                    e.offset = uint16_t(k * 16);
                    e.type = D3DDECLTYPE_FLOAT4;
                    e.method = 0;
                    e.usage = uint8_t(usage);
                    e.usageIndex = uint8_t(usageIndex);
                    continue;
                }
            }

            const uint32_t declType = DeclTypeFor(format, isSigned, isInteger, swizzleChanged);
            if (declType == 0)
            {
                LOGF_WARNING("[Xenos] unsupported vertex format {}", format);
                return nullptr;
            }

            uint32_t stream = 0;
            while (stream < layout.streamCount && layout.streams[stream].fetchConstant != constant)
                ++stream;
            if (stream == layout.streamCount)
            {
                if (layout.streamCount == 16)
                    return nullptr;
                layout.streams[layout.streamCount++] = { constant, stride };
            }

            static const bool s_positionOnly = Debug::Get("XENOS_POSITION_ONLY") != nullptr;
            if (s_positionOnly && usage != 0)
                continue;

            {
                // One line per distinct element encoding (usage, format, flags, exponent).
                static std::unordered_set<uint32_t> s_seen;
                const uint32_t signature = usage | (usageIndex << 4) | (format << 8) | (uint32_t(isSigned) << 14) |
                    (uint32_t(isInteger) << 15) | (((w1 >> 24) & 0x3F) << 16) | (uint32_t(swizzleChanged) << 22);
                if (s_seen.insert(signature).second && s_seen.size() < 200)
                    LOGF_IMPL(Utility, "Xenos", "vertex element {:p} usage {} index {} format {} signed {} integer {} swizzle 0x{:03X} (original 0x{:03X}) decl 0x{:X} offset {} stride {} exp {} w1 {:08X}",
                        (const void*)container, usage, usageIndex, format, isSigned, isInteger, w1 & 0xFFF, originalW1 & 0xFFF, declType, offset * 4, stride, int32_t(w1 << 2) >> 26, w1);
            }

            if ((usage == 1 || usage == 2) && offset == 0)
            {
                // Blend data fetched at offset 0 of the vertex (where the position is): dump the
                // patched and original fetch words once per encoding.
                static std::unordered_set<uint64_t> s_seenZero;
                if (s_seenZero.insert((uint64_t(w1) << 32) | w2).second && s_seenZero.size() < 50)
                    LOGF_IMPL(Utility, "Xenos", "blend element usage {} at offset 0: patched {:08X} {:08X} {:08X} original {:08X} {:08X} {:08X} constant {} stride {} format {} swizzle 0x{:03X}",
                        usage, uint32_t(fetch.w0), w1, w2, uint32_t(originalW0), uint32_t(originalW1), uint32_t(original[address * 3 + 2]), constant, stride, format, w1 & 0xFFF);
            }
            auto& e = declElements[count++];
            e.stream = stream;
            e.offset = uint16_t(offset * 4);
            e.type = declType;
            e.method = 0;
            e.usage = uint8_t(usage);
            e.usageIndex = uint8_t(usageIndex);
        }

        if (g_debug)
        {
            static uint32_t s_layoutsLogged = 0;
            if (s_layoutsLogged++ < 300)
            {
                std::string text;
                for (uint32_t i = 0; i < count; i++)
                    text += fmt::format(" [u{}.{} t0x{:X} s{} o{}]", uint32_t(declElements[i].usage), uint32_t(declElements[i].usageIndex), uint32_t(declElements[i].type),
                        uint32_t(declElements[i].stream), uint32_t(declElements[i].offset));
                std::string streams;
                for (uint32_t i = 0; i < layout.streamCount; i++)
                    streams += fmt::format(" (c{} stride {})", layout.streams[i].fetchConstant, layout.streams[i].stride);
                LOGF_IMPL(Utility, "Xenos", "layout {:p} vs 0x{:08X}:{} streams{}", (const void*)&layout, microcodeAddress, text, streams);
            }
        }

        auto& end = declElements[count];
        end.stream = 0xFF;
        end.offset = 0;
        end.type = D3DDECLTYPE_UNUSED;

        layout.declaration = CreateVertexDeclaration(declElements);
        return &layout;
    }

    // ---------------------------------------------------------------------------------------
    // Textures: resolve destinations are bound directly; everything else is read from guest
    // memory (untiled, endian swapped) into a cache keyed by the fetch constant, re-checked by
    // content hash once per frame.
    // ---------------------------------------------------------------------------------------
    struct TextureFormatInfo
    {
        RenderFormat format;
        uint32_t blockSize;     // texels per block edge (1 or 4)
        uint32_t bytesPerBlock;
    };

    static bool GetTextureFormat(uint32_t format, TextureFormatInfo& info)
    {
        switch (format)
        {
        case 2:  info = { RenderFormat::R8_UNORM, 1, 1 }; return true;            // k_8
        case 6:                                                                     // k_8_8_8_8
        case 50: info = { RenderFormat::R8G8B8A8_UNORM, 1, 4 }; return true;      // k_8_8_8_8_AS_16_16_16_16
        case 10: info = { RenderFormat::R8G8_UNORM, 1, 2 }; return true;          // k_8_8
        case 18:
        case 51: info = { RenderFormat::BC1_UNORM, 4, 8 }; return true;           // k_DXT1
        case 19:
        case 52: info = { RenderFormat::BC2_UNORM, 4, 16 }; return true;          // k_DXT2_3
        case 20:
        case 53: info = { RenderFormat::BC3_UNORM, 4, 16 }; return true;          // k_DXT4_5
        case 49: info = { RenderFormat::BC5_UNORM, 4, 16 }; return true;          // k_DXN
        case 59: info = { RenderFormat::BC4_UNORM, 4, 8 }; return true;           // k_DXT5A
        case 31: info = { RenderFormat::R16G16_FLOAT, 1, 4 }; return true;        // k_16_16_FLOAT
        case 32:                                                                    // k_16_16_16_16_FLOAT
        case 29: info = { RenderFormat::R16G16B16A16_FLOAT, 1, 8 }; return true;  // k_16_16_16_16_EXPAND
        case 36: info = { RenderFormat::R32_FLOAT, 1, 4 }; return true;           // k_32_FLOAT
        case 37: info = { RenderFormat::R32G32_FLOAT, 1, 8 }; return true;        // k_32_32_FLOAT
        case 38: info = { RenderFormat::R32G32B32A32_FLOAT, 1, 16 }; return true; // k_32_32_32_32_FLOAT
        default: return false;
        }
    }

    // Xenos 2D tiling (same as XGAddress2DTiledOffset).
    static uint32_t TiledOffset2DOuter(uint32_t y, uint32_t width, uint32_t log2Bpp)
    {
        const uint32_t macro = ((y >> 5) * (width >> 5)) << (log2Bpp + 7);
        const uint32_t micro = ((y & 6) << 2) << log2Bpp;
        return macro + ((micro & ~0xFu) << 1) + (micro & 0xF) + ((y & 8) << (3 + log2Bpp)) + ((y & 1) << 4);
    }

    static uint32_t TiledOffset2DInner(uint32_t x, uint32_t y, uint32_t log2Bpp, uint32_t baseOffset)
    {
        const uint32_t macro = (x >> 5) << (log2Bpp + 7);
        const uint32_t micro = (x & 7) << log2Bpp;
        const uint32_t offset = baseOffset + (macro + ((micro & ~0xFu) << 1) + (micro & 0xF));
        return ((offset & ~0x1FFu) << 3) + ((offset & 0x1C0) << 2) + (offset & 0x3F) + ((y & 16) << 7) +
            (((((y & 8) >> 2) + (x >> 3)) & 3) << 6);
    }

    static void EndianSwap(uint8_t* data, size_t size, uint32_t endian)
    {
        if (endian == 1)
        {
            auto* p = reinterpret_cast<uint16_t*>(data);
            for (size_t i = 0; i < size / 2; i++)
                p[i] = ByteSwap(p[i]);
        }
        else if (endian == 2 || endian == 3)
        {
            auto* p = reinterpret_cast<uint32_t*>(data);
            for (size_t i = 0; i < size / 4; i++)
                p[i] = endian == 2 ? ByteSwap(p[i]) : ((p[i] >> 16) | (p[i] << 16));
        }
    }

    struct CachedTexture
    {
        GuestTexture* texture = nullptr;
        uint64_t contentHash = 0;
        uint64_t sparseHash = 0;
        uint32_t checkedFrame = ~0u;
        uint32_t lastUsedFrame = 0;
        // RELIBERTY_XENOS_TEXTURE_LOG (see TextureLog below).
        uint64_t logTailHash = 0, logMipHash = 0;
        uint32_t firstUploadFrame = 0, uploads = 0;
        bool logHashed = false; // the two hashes above are of the uploaded data
    };

    static std::unordered_map<uint64_t, CachedTexture> g_textureCache;
    static uint64_t g_texturesEvicted = 0;
    static std::unordered_map<uint32_t, GuestTexture*> g_resolveByAddress;
    // Colour resolves kept through a resolution switch (ApplyResolutionScaleChange) at their old
    // scale, for addresses the game has not resolved to again since: what it renders once and keeps
    // sampling, e.g. the tree crown impostors the sun shadow casters use as their mask (without them
    // trees cast no shadow after a switch). Released at the next resolve to the address.
    static std::unordered_map<uint32_t, GuestTexture*> g_carriedResolves;
    // Bumped when a resolve replaces what an address fetches as. The per-slot fetch memo in
    // GetTexture misses until then: the same fetch words mean the same texture for the rest of
    // the frame (content is rechecked once per frame, which the first miss of the frame still does).
    static uint32_t g_resolveEpoch = 0;
    static uint32_t g_frameIndex = 0;
    static uint32_t g_streamTraceCameraFrame = UINT32_MAX;
    static const char* g_lastFinalPass = "none"; // the last tone mapping pass drawn (debug screenshots)

    // RELIBERTY_XENOS_FRAME_SUMMARY: one line per frame about the sun pass (deferred_lighting/21):
    // its reflection texture (slot 6), dReflectionParams (c209) and the reflection map resolves.
    struct FrameSummary
    {
        uint32_t sunDraws = 0, slot6 = 0, slot6Format = 0, reflectionResolves = 0, draws = 0;
        float reflectionParams[4] = {};
        float adapt[4] = {}; // rage_postfx/6 (luminance adaptation): ElapsedTime, AdaptTime, AdaptedLumMin, AdaptedLumMax (c208-c211 .x)
        float exposure = 0.0f; // rage_postfx/5 Exposure (c208.x)
        float globalScalars[4] = {}; // sun pass c39
    };
    static FrameSummary g_frameSummary;
    static const bool g_frameSummaryEnabled = Debug::Get("XENOS_FRAME_SUMMARY") != nullptr;
    static std::atomic<uint32_t> g_textureUploads{ 0 };
    static std::atomic<uint32_t> g_unsupportedTextures{ 0 };

    struct UploadArgs
    {
        GuestTexture* texture;
        const void* data;
        uint32_t size;
        uint32_t rowWidth; // texels
        uint32_t mipLevel = 0;
        uint32_t width = 0, height = 0; // of the mip level (0: the texture's)
    };

    // Resolve of one (predicated tile) rectangle: copy it from the host surface into the
    // destination texture at the same position, then clear that rectangle if requested.
    struct ResolveArgs
    {
        GuestSurface* surface;
        GuestTexture* texture;
        GuestSurface* depth;
        RenderRect rect;
        bool copy, clearColor, clearDepth;
        GuestSurface* downsampleSource; // 4x MSAA view of a 1x surface twice the size (see Resolve)
        uint32_t sampleSelect;
        int32_t expBias; // RB_COPY_DEST_INFO exponent bias: the copy is scaled by 2^expBias
        bool clamp7e3;   // the source is a 7e3 render target: clamp to [0, 31.875] (blending may leave it signed)
        bool guestResolution; // the texture is at guest resolution, each texel the average of its k x k block (2k x 2k from a downsample source)
        bool guestSample;     // with guestResolution: each texel the host texel at its guest sample position instead (k * p + k / 2)
        float color[4];
        float z;
        uint32_t stencil;
    };

    static void ProcResolve(const RenderCommand& cmd)
    {
        const auto& args = *reinterpret_cast<const ResolveArgs*>(cmd.xenos.args);
        auto& commandList = g_commandLists[g_frame];
        RenderRect rect = args.rect;
        rect.left = std::clamp<int32_t>(rect.left, 0, args.surface->width);
        rect.right = std::clamp<int32_t>(rect.right, rect.left, args.surface->width);
        rect.top = std::clamp<int32_t>(rect.top, 0, args.surface->height);
        rect.bottom = std::clamp<int32_t>(rect.bottom, rect.top, args.surface->height);
        if (rect.right <= rect.left || rect.bottom <= rect.top)
            return;
        // Host pixels from here on (surfaces and resolve textures share the internal scale).
        rect = ScaleRect(rect, args.surface->scale);
        const uint32_t textureWidth = args.texture != nullptr ? ScaledSize(args.texture->width, args.texture->scale) : 0;
        const uint32_t textureHeight = args.texture != nullptr ? ScaledSize(args.texture->height, args.texture->scale) : 0;

        // Resolves kept at guest resolution: box downsample by the integer ratio (by twice that from
        // a downsample source), or the host texel at each guest texel's sample position.
        const uint32_t boxDown = args.guestResolution && args.texture != nullptr && args.texture->scale == 1.0f &&
            args.surface->scale > 1.0f ? uint32_t(args.surface->scale + 0.5f) : 0u;
        if (args.copy && args.texture != nullptr && !RenderFormatIsDepth(args.surface->format) &&
            (args.downsampleSource != nullptr || args.expBias != 0 || args.clamp7e3 || boxDown >= 2))
        {
            static std::unique_ptr<RenderShader> s_shader;
            static std::unordered_map<RenderFormat, std::unique_ptr<RenderPipeline>> s_pipelines;
            if (s_shader == nullptr)
                s_shader = ::g_device->createShader(g_xenos_downsample_ps_spirv, sizeof(g_xenos_downsample_ps_spirv), "shaderMain", RenderShaderFormat::SPIRV);
            auto& pipeline = s_pipelines[args.texture->format];
            if (pipeline == nullptr)
            {
                RenderGraphicsPipelineDesc desc;
                desc.pipelineLayout = g_pipelineLayout.get();
                desc.vertexShader = g_copyShader.get();
                desc.pixelShader = s_shader.get();
                desc.renderTargetFormat[0] = args.texture->format;
                desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
                desc.renderTargetCount = 1;
                pipeline = ::g_device->createGraphicsPipeline(desc);
            }

            GuestSurface* source = args.downsampleSource != nullptr ? args.downsampleSource : args.surface;
            if (PopulateBarriersForStretchRect(source, nullptr))
            {
                FlushBarriers();
                ExecutePendingStretchRectCommands(source, nullptr);
            }
            AddBarrier(source, RenderTextureLayout::SHADER_READ);
            AddBarrier(args.texture, RenderTextureLayout::COLOR_WRITE);
            FlushBarriers();

            auto& framebuffer = args.texture->framebuffers[0];
            if (framebuffer == nullptr)
            {
                RenderFramebufferDesc desc;
                desc.colorAttachments = const_cast<const RenderTexture**>(&args.texture->texture);
                desc.colorAttachmentsCount = 1;
                framebuffer = ::g_device->createFramebuffer(desc);
            }
            if (g_framebuffer != framebuffer.get())
            {
                commandList->setFramebuffer(framebuffer.get());
                g_framebuffer = framebuffer.get();
            }
            RenderRect target(rect.left, rect.top, std::min<int32_t>(rect.right, textureWidth),
                std::min<int32_t>(rect.bottom, textureHeight));
            if (boxDown >= 2)
            {
                const RenderRect r = ScaleRect(RenderRect(std::clamp<int32_t>(args.rect.left, 0, args.surface->width), std::clamp<int32_t>(args.rect.top, 0, args.surface->height),
                    std::clamp<int32_t>(args.rect.right, 0, args.surface->width), std::clamp<int32_t>(args.rect.bottom, 0, args.surface->height)), args.texture->scale);
                target = RenderRect(r.left, r.top, std::min<int32_t>(r.right, textureWidth), std::min<int32_t>(r.bottom, textureHeight));
            }
            // The guest's sample selects >= 4 (averages) all mean "average all four" in the shader; 5-7
            // are the shader's own box downsamples (boxDown) and must not leak through from the guest.
            // Without a downsample source the guest's select is 0; 1-3 there are the guest samples.
            const uint32_t sampleSelect = boxDown >= 2 ? std::min(boxDown, 4u) + (args.guestSample ? -1 : 3) : std::min(args.sampleSelect, 4u);
            commandList->setPipeline(pipeline.get());
            commandList->setViewports(RenderViewport(0.0f, 0.0f, float(textureWidth), float(textureHeight), 0.0f, 1.0f));
            commandList->setScissors(target);
            assert(source->descriptorIndex < (1u << 23));
            const uint32_t pushConstant = source->descriptorIndex | (args.clamp7e3 ? (1u << 23) : 0u) | ((sampleSelect & 7) << 24) |
                (args.downsampleSource != nullptr ? (1u << 27) : 0u) | (uint32_t(std::clamp(args.expBias, -8, 7)) << 28);
            commandList->setGraphicsPushConstants(0, &pushConstant, 0, sizeof(uint32_t));
            commandList->drawInstanced(6, 1, 0, 0);
            AddBarrier(args.texture, RenderTextureLayout::SHADER_READ);
            FlushBarriers();

            g_dirtyStates.renderTargetAndDepthStencil = true;
            g_dirtyStates.viewport = true;
            g_dirtyStates.pipelineState = true;
            g_dirtyStates.scissorRect = true;
            g_dirtyStates.vertexShaderConstants = true;
            g_dirtyStates.depthBias = true;
        }
        // Depth resolves copy depth and stencil (both images are D32_FLOAT_S8_UINT depth targets).
        else if (args.copy && args.texture != nullptr && rect.left < int32_t(textureWidth) && rect.top < int32_t(textureHeight))
        {
            AddBarrier(args.surface, RenderTextureLayout::COPY_SOURCE);
            AddBarrier(args.texture, RenderTextureLayout::COPY_DEST);
            FlushBarriers();
            RenderBox box;
            box.left = rect.left;
            box.top = rect.top;
            box.right = std::min<int32_t>(rect.right, textureWidth);
            box.bottom = std::min<int32_t>(rect.bottom, textureHeight);
            box.front = 0;
            box.back = 1;
            commandList->copyTextureRegion(RenderTextureCopyLocation::Subresource(args.texture->texture, 0),
                RenderTextureCopyLocation::Subresource(args.surface->texture, 0), rect.left, rect.top, 0, &box);
            AddBarrier(args.texture, RenderTextureLayout::SHADER_READ);
            FlushBarriers();
        }

        if (args.clearColor || args.clearDepth)
        {
            GuestSurface* color = args.clearColor ? args.surface : nullptr;
            GuestSurface* depth = args.clearDepth ? args.depth : nullptr;
            if (color != nullptr && PopulateBarriersForStretchRect(color, nullptr))
            {
                FlushBarriers();
                ExecutePendingStretchRectCommands(color, nullptr);
            }
            if (depth != nullptr && PopulateBarriersForStretchRect(nullptr, depth))
            {
                FlushBarriers();
                ExecutePendingStretchRectCommands(nullptr, depth);
            }
            AddBarrier(color, RenderTextureLayout::COLOR_WRITE);
            AddBarrier(depth, RenderTextureLayout::DEPTH_WRITE);
            FlushBarriers();
            if (color != nullptr)
            {
                SetFramebuffer(color, nullptr, true);
                commandList->clearColor(0, RenderColor(args.color[0], args.color[1], args.color[2], args.color[3]), &rect, 1);
            }
            if (depth != nullptr)
            {
                SetFramebuffer(nullptr, depth, true);
                commandList->clearDepthStencil(true, true, args.z, args.stencil, &rect, 1);
            }
            // The next draw must bind its own targets again.
            g_dirtyStates.renderTargetAndDepthStencil = true;
        }
    }

    // ---------------------------------------------------------------------------------------
    // D3D's Clear: a 3-vertex rect list drawn with built-in immediate shaders. The vertex shader
    // fetches float3 screen-space position + float4 color (stride 7 dwords) from vertex fetch
    // constant 0 and outputs them unchanged (PA_CL_VTE_CNTL 0x300); the pixel shader outputs the
    // color. Depth/stencil state "always + write/replace" makes it a depth/stencil clear.
    // ---------------------------------------------------------------------------------------
    static constexpr uint32_t kClearVertexShader[27] = {
        0x30052003, 0x00001200, 0xC4000000, 0x00001005, 0x00001200, 0xC2000000, 0x00001006, 0x10071200, 0x22000000,
        0x30081000, 0x00393A88, 0x00000007, 0x00080000, 0x40263688, 0x00000300, 0xC80F8000, 0x00000000, 0xC2000000,
        0xC80F803E, 0x00000000, 0xC2010100, 0xC8000000, 0x00000000, 0x02000000, 0x00000000, 0x00000000, 0x00000000 };

    struct ClearArgs
    {
        GuestSurface* color[4];
        GuestSurface* depth;
        RenderRect rect;
        bool clearDepth, clearStencil;
        float colorValue[4];
        float z;
        uint32_t stencil;
    };

    static std::atomic<uint32_t> g_emulatedClears{ 0 };

    static void ProcClear(const RenderCommand& cmd)
    {
        const auto& args = *reinterpret_cast<const ClearArgs*>(cmd.xenos.args);
        auto& commandList = g_commandLists[g_frame];
        auto clampRect = [&](GuestSurface* surface)
        {
            RenderRect rect = args.rect;
            rect.left = std::clamp<int32_t>(rect.left, 0, surface->width);
            rect.right = std::clamp<int32_t>(rect.right, rect.left, surface->width);
            rect.top = std::clamp<int32_t>(rect.top, 0, surface->height);
            rect.bottom = std::clamp<int32_t>(rect.bottom, rect.top, surface->height);
            return ScaleRect(rect, surface->scale);
        };

        for (GuestSurface* color : args.color)
        {
            if (color == nullptr)
                continue;
            const RenderRect rect = clampRect(color);
            if (rect.right <= rect.left || rect.bottom <= rect.top)
                continue;
            if (PopulateBarriersForStretchRect(color, nullptr))
            {
                FlushBarriers();
                ExecutePendingStretchRectCommands(color, nullptr);
            }
            AddBarrier(color, RenderTextureLayout::COLOR_WRITE);
            FlushBarriers();
            SetFramebuffer(color, nullptr, true);
            commandList->clearColor(0, RenderColor(args.colorValue[0], args.colorValue[1], args.colorValue[2], args.colorValue[3]), &rect, 1);
        }

        if (args.depth != nullptr && (args.clearDepth || args.clearStencil))
        {
            const RenderRect rect = clampRect(args.depth);
            if (rect.right > rect.left && rect.bottom > rect.top)
            {
                if (PopulateBarriersForStretchRect(nullptr, args.depth))
                {
                    FlushBarriers();
                    ExecutePendingStretchRectCommands(nullptr, args.depth);
                }
                AddBarrier(args.depth, RenderTextureLayout::DEPTH_WRITE);
                FlushBarriers();
                SetFramebuffer(nullptr, args.depth, true);
                commandList->clearDepthStencil(args.clearDepth, args.clearStencil, args.z, args.stencil, &rect, 1);
            }
        }

        // The next draw must bind its own targets again.
        g_dirtyStates.renderTargetAndDepthStencil = true;
    }

    static void ProcUploadTexture(const RenderCommand& cmd)
    {
        const auto& args = *reinterpret_cast<const UploadArgs*>(cmd.xenos.args);
        AddBarrier(args.texture, RenderTextureLayout::COPY_DEST);
        FlushBarriers();
        auto allocation = g_uploadAllocators[g_frame].allocate(args.size, PLACEMENT_ALIGNMENT);
        memcpy(allocation.memory, args.data, args.size);
        g_commandLists[g_frame]->copyTextureRegion(
            RenderTextureCopyLocation::Subresource(args.texture->texture, args.mipLevel),
            RenderTextureCopyLocation::PlacedFootprint(allocation.buffer, args.texture->format, args.width ? args.width : args.texture->width,
                args.height ? args.height : args.texture->height, 1, args.rowWidth, allocation.offset));
    }

    static RenderSwizzle ConvertSwizzle(uint32_t value)
    {
        switch (value & 7)
        {
        case 0: return RenderSwizzle::R;
        case 1: return RenderSwizzle::G;
        case 2: return RenderSwizzle::B;
        case 3: return RenderSwizzle::A;
        case 4: return RenderSwizzle::ZERO;
        default: return RenderSwizzle::ONE;
        }
    }

    // Resolve destinations are padded (pitch is a multiple of 32, heights of tiles), while shaders
    // sample with normalized coordinates over the size in their fetch constant. Smaller fetches of a
    // resolve texture get a cropped copy of its top-left region, refreshed after each resolve.
    static std::unordered_map<uint32_t, uint32_t> g_resolveGenerations;

    struct CroppedResolve
    {
        GuestTexture* texture = nullptr;
        uint32_t generation = ~0u;
    };
    static std::unordered_map<uint64_t, CroppedResolve> g_croppedResolves;

    struct CopyRegionArgs
    {
        GuestTexture* source;
        GuestTexture* destination;
        uint32_t width, height;
        uint32_t destinationX = 0, destinationY = 0;
        uint32_t destinationMip = 0;
    };

    static void ProcCopyRegion(const RenderCommand& cmd)
    {
        const auto& args = *reinterpret_cast<const CopyRegionArgs*>(cmd.xenos.args);
        AddBarrier(args.source, RenderTextureLayout::COPY_SOURCE);
        AddBarrier(args.destination, RenderTextureLayout::COPY_DEST);
        FlushBarriers();
        const float scale = args.source->scale;
        const uint32_t destinationX = uint32_t(std::floor(args.destinationX * scale + 0.001f));
        const uint32_t destinationY = uint32_t(std::floor(args.destinationY * scale + 0.001f));
        // Fractional scales round sizes up: keep the box inside both images.
        const uint32_t sourceWidth = ScaledSize(args.source->width, scale), sourceHeight = ScaledSize(args.source->height, scale);
        const uint32_t destinationWidth = std::max(1u, ScaledSize(args.destination->width, args.destination->scale) >> args.destinationMip);
        const uint32_t destinationHeight = std::max(1u, ScaledSize(args.destination->height, args.destination->scale) >> args.destinationMip);
        RenderBox box;
        box.left = 0;
        box.top = 0;
        box.right = std::min({ ScaledSize(args.width, scale), sourceWidth, destinationWidth > destinationX ? destinationWidth - destinationX : 0u });
        box.bottom = std::min({ ScaledSize(args.height, scale), sourceHeight, destinationHeight > destinationY ? destinationHeight - destinationY : 0u });
        box.front = 0;
        box.back = 1;
        if (box.right > 0 && box.bottom > 0)
            g_commandLists[g_frame]->copyTextureRegion(RenderTextureCopyLocation::Subresource(args.destination->texture, args.destinationMip),
                RenderTextureCopyLocation::Subresource(args.source->texture, 0), destinationX, destinationY, 0, &box);
        AddBarrier(args.source, RenderTextureLayout::SHADER_READ);
        AddBarrier(args.destination, RenderTextureLayout::SHADER_READ);
        FlushBarriers();
    }

    static GuestTexture* GetCroppedResolve(uint32_t address, GuestTexture* full, uint32_t width, uint32_t height)
    {
        auto& cropped = g_croppedResolves[(uint64_t(address) << 32) | (uint64_t(width) << 16) | height];
        if (cropped.texture == nullptr)
        {
            auto texture = g_userHeap.AllocPhysical<GuestTexture>(ResourceType::Texture);
            texture->textureHolder = ::g_device->createTexture(RenderTextureDesc::Texture2D(ScaledSize(width, full->scale), ScaledSize(height, full->scale), 1, full->format));
            texture->texture = texture->textureHolder.get();
            texture->width = width;
            texture->height = height;
            texture->scale = full->scale;
            texture->format = full->format;
            texture->viewDimension = RenderTextureViewDimension::TEXTURE_2D;
            RenderTextureViewDesc viewDesc;
            viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
            viewDesc.format = full->format;
            viewDesc.mipLevels = 1;
            texture->textureView = texture->texture->createTextureView(viewDesc);
            texture->descriptorIndex = g_textureDescriptorAllocator.allocate();
            g_textureDescriptorSet->setTexture(texture->descriptorIndex, texture->texture, RenderTextureLayout::SHADER_READ, texture->textureView.get());
            texture->AddRef();
            cropped.texture = texture;
        }
        const uint32_t generation = g_resolveGenerations[address];
        if (cropped.generation != generation)
        {
            cropped.generation = generation;
            CopyRegionArgs args{ full, cropped.texture, width, height };
            RenderCommand cmd;
            cmd.type = RenderCommandType::XenosCopyRegion;
            cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
            g_renderQueue.enqueue(cmd);
        }
        return cropped.texture;
    }

    // ---------------------------------------------------------------------------------------
    // Atlases: GTA IV renders shadow cascades separately and resolves each into its place inside
    // one larger texture (base address inside it, destination pitch = atlas width). A fetch of
    // the whole region gets a host texture composed from those resolves.
    // The composite follows the resolves within the frame, like guest memory does: the local
    // lights' shadow atlas (2048x2048 k_16_16_FLOAT, one dual-paraboloid tile per light) is
    // fetched by the shadow pass's first draws (shadowsmartblit) before the game resolves this
    // frame's light tiles into it, and by the light volumes (deferred_lighting/2) after. Composed
    // once per frame, the volumes read the previous frame's tiles; when the game swapped two
    // lights' tiles, a light marched against the other light's shadow map for that frame and
    // its stencil volume collapsed (issue #15).
    // ---------------------------------------------------------------------------------------
    // RELIBERTY_XENOS_COMPOSE_PER_FRAME: the old once-per-frame composition of atlases and mip
    // chains, for A/B tests.
    static const bool g_composePerFrame = Debug::Get("XENOS_COMPOSE_PER_FRAME") != nullptr;

    struct ResolveRegion
    {
        GuestTexture* texture;
        uint32_t width, height;   // valid extent inside the resolve texture
        uint32_t destPitch;       // texels
        uint32_t bytesPerPixel;
        uint32_t generation;
        bool depthUnorm = false; // depth resolve of a k_24_8 (not k_24_8_FLOAT) depth buffer
    };
    static std::unordered_map<uint32_t, ResolveRegion> g_resolveRegions;

    struct Atlas
    {
        GuestTexture* texture = nullptr;
        uint32_t checkpoint = ~0u; // g_resolveEpoch of the last composition (frame index with XENOS_COMPOSE_PER_FRAME)
        std::unordered_map<uint32_t, uint32_t> copiedGenerations; // region base -> generation
        std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> positions; // region base -> texel position
    };
    static std::unordered_map<uint64_t, Atlas> g_atlases;
    static std::atomic<uint32_t> g_atlasCopies{ 0 };

    // Texel position of a byte offset inside a (tiled) texture, at 32x32 tile granularity.
    static bool AtlasPosition(uint32_t byteOffset, uint32_t width, uint32_t height, uint32_t bytesPerPixel, bool tiled, uint32_t& x, uint32_t& y)
    {
        if (byteOffset % bytesPerPixel != 0)
            return false;
        const uint32_t texel = byteOffset / bytesPerPixel;
        const uint32_t alignedPitch = (width + 31) & ~31u;
        if (!tiled)
        {
            x = texel % alignedPitch;
            y = texel / alignedPitch;
            return y < height;
        }
        const uint32_t log2Bpp = std::countr_zero(bytesPerPixel);
        for (uint32_t ty = 0; ty < height; ty += 32)
        {
            const uint32_t rowOffset = TiledOffset2DOuter(ty, alignedPitch, log2Bpp);
            for (uint32_t tx = 0; tx < width; tx += 32)
            {
                if ((TiledOffset2DInner(tx, ty, log2Bpp, rowOffset) >> log2Bpp) == texel)
                {
                    x = tx;
                    y = ty;
                    return true;
                }
            }
        }
        return false;
    }

    // ---------------------------------------------------------------------------------------
    // Depth resolves fetched as k_8_8_8_8 color (see xenos_depth_to_color_ps): GTA IV's deferred
    // lighting reads the G-buffer stencil (material flags, e.g. reflective) this way. Host depth
    // resolves are D32_FLOAT_S8 textures, so a derived RGBA8 copy holding the EDRAM word bytes is
    // rebuilt after each resolve. Sampling the depth texture itself gave depth bytes as "stencil",
    // and surfaces switched between lighting models with distance and camera angle.
    // ---------------------------------------------------------------------------------------
    struct DepthToColorArgs
    {
        GuestTexture* depth;
        uint32_t stencilDescriptorIndex; // bit 31: unorm24 depth
        GuestTexture* color;
    };

    struct DepthAsColor
    {
        GuestTexture* source = nullptr;
        GuestTexture* texture = nullptr;
        std::unique_ptr<RenderTextureView> stencilView;
        uint32_t stencilDescriptorIndex = 0;
        uint32_t generation = ~0u;
    };
    static std::unordered_map<uint64_t, DepthAsColor> g_depthAsColor;
    static std::unordered_map<uint32_t, GuestTexture*> g_depthAsColorDebug; // screenshot lookup: address | 1
    static std::unordered_map<const RenderTexture*, std::unique_ptr<RenderFramebuffer>> g_depthToColorFramebuffers; // render thread
    static std::atomic<uint32_t> g_depthAsColorUpdates{ 0 };

    static void ProcDepthToColor(const RenderCommand& cmd)
    {
        const auto& args = *reinterpret_cast<const DepthToColorArgs*>(cmd.xenos.args);
        auto& commandList = g_commandLists[g_frame];

        static std::unique_ptr<RenderShader> s_shader;
        static std::unique_ptr<RenderPipeline> s_pipeline;
        auto& s_framebuffers = g_depthToColorFramebuffers;
        if (s_pipeline == nullptr)
        {
            s_shader = ::g_device->createShader(g_xenos_depth_to_color_ps_spirv, sizeof(g_xenos_depth_to_color_ps_spirv), "shaderMain", RenderShaderFormat::SPIRV);
            RenderGraphicsPipelineDesc desc;
            desc.pipelineLayout = g_pipelineLayout.get();
            desc.vertexShader = g_copyShader.get();
            desc.pixelShader = s_shader.get();
            desc.renderTargetFormat[0] = RenderFormat::R8G8B8A8_UNORM;
            desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
            desc.renderTargetCount = 1;
            s_pipeline = ::g_device->createGraphicsPipeline(desc);
        }

        AddBarrier(args.depth, RenderTextureLayout::SHADER_READ);
        AddBarrier(args.color, RenderTextureLayout::COLOR_WRITE);
        FlushBarriers();
        auto& framebuffer = s_framebuffers[args.color->texture];
        if (framebuffer == nullptr)
        {
            RenderFramebufferDesc desc;
            desc.colorAttachments = const_cast<const RenderTexture**>(&args.color->texture);
            desc.colorAttachmentsCount = 1;
            framebuffer = ::g_device->createFramebuffer(desc);
        }
        if (g_framebuffer != framebuffer.get())
        {
            commandList->setFramebuffer(framebuffer.get());
            g_framebuffer = framebuffer.get();
        }
        commandList->setPipeline(s_pipeline.get());
        const uint32_t colorWidth = ScaledSize(args.color->width, args.color->scale), colorHeight = ScaledSize(args.color->height, args.color->scale);
        commandList->setViewports(RenderViewport(0.0f, 0.0f, float(colorWidth), float(colorHeight), 0.0f, 1.0f));
        commandList->setScissors(RenderRect(0, 0, colorWidth, colorHeight));
        const uint32_t pushConstants[2] = { args.depth->descriptorIndex, args.stencilDescriptorIndex };
        commandList->setGraphicsPushConstants(0, pushConstants, 0, sizeof(pushConstants));
        commandList->drawInstanced(6, 1, 0, 0);
        AddBarrier(args.color, RenderTextureLayout::SHADER_READ);
        FlushBarriers();

        g_dirtyStates.renderTargetAndDepthStencil = true;
        g_dirtyStates.viewport = true;
        g_dirtyStates.pipelineState = true;
        g_dirtyStates.scissorRect = true;
        g_dirtyStates.vertexShaderConstants = true; // the push constants invalidate them (Vulkan)
        g_dirtyStates.pixelShaderConstants = true;
        g_dirtyStates.sharedConstants = true;
        g_dirtyStates.depthBias = true;
    }

    // ---------------------------------------------------------------------------------------
    // Edge anti-aliasing (see xenos_edge_codes_ps): before the final composite, write the edge
    // codes PS_AAMergeFragments finds in the console's 2x MSAA G-buffer into G-buffer 2's alpha,
    // found in the scene depth the composite also binds.
    // ---------------------------------------------------------------------------------------
    // The post-processing shaders of GTA IV (rage_postfx) and of the episodes (rage_postfx_e1, _e2):
    // the same numbers up to 25, then the episodes' own final composites. Returns the number, -1 for
    // any other shader.
    static int32_t PostFxShader(const GuestShader* ps)
    {
        if (ps == nullptr || ps->shaderCacheEntry == nullptr)
            return -1;
        std::string_view name = ps->shaderCacheEntry->filename;
        const auto skip = [&](std::string_view prefix)
        {
            const bool match = name.substr(0, prefix.size()) == prefix;
            if (match)
                name.remove_prefix(prefix.size());
            return match;
        };
        if (!skip("shaders/") || (skip("loose/"), !skip("rage_postfx")))
            return -1;
        if (!skip("_e1"))
            skip("_e2");
        int32_t number = -1;
        if (!skip("/") || std::from_chars(name.data(), name.data() + name.size(), number).ec != std::errc())
            return -1;
        return number;
    }
    // A final composite's inputs: the texture slots of the scene depth (-1: it takes none, see
    // g_postFxDepth) and of the scene's colour, whose taps 0.5-1.5 texels away the edge codes choose.
    struct FinalComposite
    {
        int32_t depthSlot = -1;
        int32_t colorSlot = -1; // -1: no edge blending
        bool valid = false;
    };
    static FinalComposite GetFinalComposite(int32_t postFx)
    {
        if ((postFx >= 12 && postFx <= 19) || // with and without motion blur, strong depth of field, its debug view
            (postFx >= 26 && postFx <= 29) || // the episodes', with film grain
            postFx == 31)                     // the episodes', without bloom, with motion blur
            return { 1, 2, true };
        if (postFx == 30)                     // the episodes', without bloom or depth of field
            return { -1, 1, true };
        if (postFx == 22)                     // PS_Simple
            return { 1, -1, true };
        return {};
    }
    // The scene depth the fog passes (20, 21, 24, 25) sampled last, and in which frame: they run just
    // before the composite, in slot 0 what the other composites have in slot 1.
    static GuestTexture* g_postFxDepth = nullptr;
    static uint32_t g_postFxDepthFrame = ~0u;

    struct EdgeCodesArgs
    {
        GuestTexture* target; // G-buffer 2 (composite slot 0), RGBA8
        GuestTexture* depth;  // scene depth (composite slot 1)
        uint32_t flags;       // see xenos_edge_codes_ps
    };

    static void ProcEdgeCodes(const RenderCommand& cmd)
    {
        const auto& args = *reinterpret_cast<const EdgeCodesArgs*>(cmd.xenos.args);
        auto& commandList = g_commandLists[g_frame];

        static std::unique_ptr<RenderShader> s_shader;
        static std::unique_ptr<RenderPipeline> s_pipeline;
        static std::unordered_map<const RenderTexture*, std::unique_ptr<RenderFramebuffer>> s_framebuffers;
        if (s_pipeline == nullptr)
        {
            s_shader = ::g_device->createShader(g_xenos_edge_codes_ps_spirv, sizeof(g_xenos_edge_codes_ps_spirv), "shaderMain", RenderShaderFormat::SPIRV);
            RenderGraphicsPipelineDesc desc;
            desc.pipelineLayout = g_pipelineLayout.get();
            desc.vertexShader = g_copyShader.get();
            desc.pixelShader = s_shader.get();
            desc.renderTargetFormat[0] = RenderFormat::R8G8B8A8_UNORM;
            desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
            desc.renderTargetBlend[0].renderTargetWriteMask = uint8_t(RenderColorWriteEnable::ALPHA);
            desc.renderTargetCount = 1;
            s_pipeline = ::g_device->createGraphicsPipeline(desc);
        }

        AddBarrier(args.depth, RenderTextureLayout::SHADER_READ);
        AddBarrier(args.target, RenderTextureLayout::COLOR_WRITE);
        FlushBarriers();
        auto& framebuffer = s_framebuffers[args.target->texture];
        if (framebuffer == nullptr)
        {
            RenderFramebufferDesc desc;
            desc.colorAttachments = const_cast<const RenderTexture**>(&args.target->texture);
            desc.colorAttachmentsCount = 1;
            framebuffer = ::g_device->createFramebuffer(desc);
        }
        if (g_framebuffer != framebuffer.get())
        {
            commandList->setFramebuffer(framebuffer.get());
            g_framebuffer = framebuffer.get();
        }
        commandList->setPipeline(s_pipeline.get());
        const uint32_t width = ScaledSize(args.target->width, args.target->scale), height = ScaledSize(args.target->height, args.target->scale);
        commandList->setViewports(RenderViewport(0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f));
        commandList->setScissors(RenderRect(0, 0, width, height));
        const uint32_t pushConstants[2] = { args.depth->descriptorIndex, args.flags };
        commandList->setGraphicsPushConstants(0, pushConstants, 0, sizeof(pushConstants));
        commandList->drawInstanced(6, 1, 0, 0);
        AddBarrier(args.target, RenderTextureLayout::SHADER_READ);
        FlushBarriers();

        g_dirtyStates.renderTargetAndDepthStencil = true;
        g_dirtyStates.viewport = true;
        g_dirtyStates.pipelineState = true;
        g_dirtyStates.scissorRect = true;
        g_dirtyStates.vertexShaderConstants = true; // the push constants invalidate them (Vulkan)
        g_dirtyStates.pixelShaderConstants = true;
        g_dirtyStates.sharedConstants = true;
        g_dirtyStates.depthBias = true;
    }

    // Temporal AA (issue #47; Config::TemporalAA, dev builds: the live file taa, updated at each
    // swap; the Pause > Game > Graphics "Anti-aliasing" row drives both). The camera projection
    // gWorldViewProj (vertex shader float4 registers c8-c11, the only constant there in every
    // shader that has it, tagged SHADER_TRAIT_WORLD_VIEW_PROJ by XenosRecomp) is jittered by a
    // sub-pixel Halton offset per frame; the jittered matrix and the viewport registers of every
    // scene draw are remembered by its depth surface and by the depth resolve texture the final
    // composite (rage_postfx/12-19, /22) samples, so at the composite the current and previous
    // frame's matrices are known and the output can be accumulated (ProcTaa, xenos_taa_ps).
    static bool g_temporalAA = false;
    static uint32_t g_taaJitterIndex = 0;
    static float g_taaClipGamma = 1.25f;   // variance box half-width (sigmas); dev: live file taa_tune "<gamma> <blend>"
    static float g_taaHistoryBlend = 0.97f; // the still-scene history weight (xenos_taa_ps lowers it with motion)
    static uint32_t g_taaUnionFrames = 3;   // previous frames' 3x3 boxes in the clip box; dev: live file taa_union "<still> [<moving>]"
    static uint32_t g_taaUnionFramesMoving = 3; // the same while the camera moves (each reprojected on its own)
    static float g_taaDynamicBlend = 0.5f;  // history weight cap on characters and vehicles (< 0: off); dev: taa_dynamic
    static float g_taaSharpen = 0.6f;       // sharpening of the shown image, not of the history (0: none); dev: taa_sharpen
    static bool g_taaRange = true;          // the test whether the image only repeats the jitter's cycle; dev: taa_range 0 turns it off
    static int32_t g_taaFixedPhase = -1; // dev: live file taa_phase (0-7) pins the Halton phase, -1 cycles
    // This frame's place in the jitter's cycle. The eight offsets come in another order every cycle,
    // so that what happens every 8 frames (a rifle's flash at 60 fps) meets another offset each
    // time: xenos_taa_ps compares a pixel with itself at the same offset, and took such flashes for
    // the jitter's own flicker. With these masks and the two cycles it waits, no steady rate between 2
    // and 30 frames passes the test.
    static uint32_t TaaPhase()
    {
        constexpr uint32_t masks[4] = { 0, 5, 3, 6 };
        return g_taaFixedPhase >= 0 ? uint32_t(g_taaFixedPhase) & 7 : (g_taaJitterIndex & 7) ^ masks[(g_taaJitterIndex >> 3) & 3];
    }
    static uint32_t g_taaJitterFrame = ~0u;   // frame index of the last jittered draw
    static float g_taaFrameJitter[2] = {};    // its jitter (guest pixels): the TAA pass takes it back out
    static bool g_taaConstantsJittered = false; // the device's c8-c11 hold the last draw's jittered matrix
    static float g_taaJitterScale = 1.0f; // dev: live file taa_jitter_scale magnifies the jitter (who moves with whom)
    static bool g_taaDitherOpaqueA2M = false; // dev: live file taa_a2m_dither, the old guest-grid dither, opaque alpha-to-mask too
    static std::vector<std::string> g_taaNoJitter; // dev: live file taa_nojitter, shader name patterns never jittered
    static int32_t g_overlayBiasOverride = -1;   // dev: live file overlay_bias "<constant> <slope>" (see the draw)
    static float g_overlaySlopeOverride = 0.0f;
    struct TaaView
    {
        float rows[4][4]; // gWorldViewProj before the jitter:clip = p.x*rows[0] + p.y*rows[1] + p.z*rows[2] + rows[3]
        float xScale, xOffset, yScale, yOffset, zScale, zOffset;
        const char* shader; // the vertex shader of the draw that recorded it (the stats log)
        GuestSurface* surface; // the depth surface it was drawn into
        // The G-buffer's depth resolve, whose stencil holds the game's material flags (pedestrian,
        // vehicle). Not the composite's own depth: before the lighting the game restores the scene
        // depth from this texture and rewrites the stencil (0xFF on geometry, 0x80 on sky).
        GuestTexture* material;
    };
    static TaaView g_taaLastView, g_taaLastPrevView; // the last composite's pair (the stats log)
    static std::unordered_map<GuestSurface*, TaaView> g_taaViews;           // this frame, by depth surface
    static std::unordered_map<GuestTexture*, TaaView> g_taaViewByTexture;  // this frame, by depth resolve texture
    static std::unordered_map<GuestTexture*, TaaView> g_taaPrevViewByTexture; // the frame before
    static std::unordered_map<GuestSurface*, GuestTexture*> g_taaMaterials; // this frame: depth surface -> the G-buffer resolve it was restored from
    static uint32_t g_taaLastFrame = ~0u; // frame index of the last accumulated composite (scene-cut reset)
    // The depth surface of the scene the last accumulated composite reprojected (compared only, never
    // dereferenced): the draws into it are the ones jittered.
    static GuestSurface* g_taaSceneDepth = nullptr;
    static uint32_t g_taaDebugView = 0;   // live file taa = 2: tint where the history is used (green) or not (red); 3: motion

    // Debug views on: how far apart the view-projections of the frame's depth-writing draws are
    // (max abs difference of the rows, relative to the largest element), the stats log.
    static float g_taaViewSpread = 0.0f;
    static GuestSurface* g_taaSpreadSurface = nullptr;
    static TaaView g_taaSpreadFirst = {};

    // view.rows = gWorldViewProj (row-vector convention) -> the camera's view-projection, with the
    // world matrix in c0-c3 (affine: last column 0 0 0 1). False when it is not affine or not
    // invertible (the draw is not recorded).
    static bool TaaViewProjection(const uint32_t* aluConstants, TaaView& view)
    {
        double w[4][4];
        for (uint32_t r = 0; r < 4; r++)
            for (uint32_t k = 0; k < 4; k++)
                w[r][k] = std::bit_cast<float>(ByteSwap(aluConstants[r * 4 + k]));
        if (std::fabs(w[0][3]) + std::fabs(w[1][3]) + std::fabs(w[2][3]) + std::fabs(w[3][3] - 1.0) > 1e-4)
            return false;
        // Inverse of the affine matrix: rotation-scale block inverted, translation -t * R^-1.
        const double det = w[0][0] * (w[1][1] * w[2][2] - w[1][2] * w[2][1]) -
            w[0][1] * (w[1][0] * w[2][2] - w[1][2] * w[2][0]) + w[0][2] * (w[1][0] * w[2][1] - w[1][1] * w[2][0]);
        if (std::fabs(det) < 1e-12)
            return false;
        double inv[4][4] = {};
        inv[0][0] = (w[1][1] * w[2][2] - w[1][2] * w[2][1]) / det;
        inv[0][1] = (w[0][2] * w[2][1] - w[0][1] * w[2][2]) / det;
        inv[0][2] = (w[0][1] * w[1][2] - w[0][2] * w[1][1]) / det;
        inv[1][0] = (w[1][2] * w[2][0] - w[1][0] * w[2][2]) / det;
        inv[1][1] = (w[0][0] * w[2][2] - w[0][2] * w[2][0]) / det;
        inv[1][2] = (w[0][2] * w[1][0] - w[0][0] * w[1][2]) / det;
        inv[2][0] = (w[1][0] * w[2][1] - w[1][1] * w[2][0]) / det;
        inv[2][1] = (w[0][1] * w[2][0] - w[0][0] * w[2][1]) / det;
        inv[2][2] = (w[0][0] * w[1][1] - w[0][1] * w[1][0]) / det;
        for (uint32_t k = 0; k < 3; k++)
            inv[3][k] = -(w[3][0] * inv[0][k] + w[3][1] * inv[1][k] + w[3][2] * inv[2][k]);
        inv[3][3] = 1.0;
        float vp[4][4];
        for (uint32_t r = 0; r < 4; r++)
            for (uint32_t k = 0; k < 4; k++)
            {
                double sum = 0.0;
                for (uint32_t i = 0; i < 4; i++)
                    sum += inv[r][i] * view.rows[i][k];
                vp[r][k] = float(sum);
            }
        memcpy(view.rows, vp, sizeof(vp));
        if (g_taaDebugView != 0)
        {
            if (g_taaSpreadSurface != view.surface)
            {
                g_taaSpreadSurface = view.surface;
                g_taaSpreadFirst = view;
            }
            else
            {
                float largest = 0.0f, diff = 0.0f;
                for (uint32_t r = 0; r < 4; r++)
                    for (uint32_t k = 0; k < 4; k++)
                    {
                        largest = std::max(largest, std::fabs(g_taaSpreadFirst.rows[r][k]));
                        diff = std::max(diff, std::fabs(g_taaSpreadFirst.rows[r][k] - vp[r][k]));
                    }
                g_taaViewSpread = std::max(g_taaViewSpread, diff / std::max(largest, 1e-6f));
            }
        }
        return true;
    }

    // What happened at the composites, logged every 120 frames while temporal AA is on.
    struct TaaStats
    {
        uint32_t accumulated, resetNoPrev, resetGap, noView, badInputs;
    };
    static TaaStats g_taaStats = {};
    // Debug views on: depth-tested draws before the frame's composite that were not jittered, by
    // vertex shader and reason (they z-fight with the jittered depth through the Halton pattern).
    static std::map<std::string, uint32_t> g_taaUnjittered;
    // Render thread only (ProcTaa); size-keyed, dropped on a resolution scale change (ProcRescale).
    static GuestTexture* g_taaHistory[2] = {};
    static GuestTexture* g_taaCurrent = nullptr; // this frame's composite, copied (the target is bound while the pass runs)
    // What the clip box needs of the last frames (the ring: this frame's and the three before it): the
    // colour box of each pixel's 3x3 and the nearest depth in it, packed in 64 bits (PackBox in
    // xenos_taa_ps). Written by the accumulation, which goes through the 3x3 anyway; reading the
    // frames themselves took 27 texels a pixel, as much as the rest of the pass.
    static constexpr uint32_t TAA_BOX_RING = 4;
    static GuestTexture* g_taaBoxes[TAA_BOX_RING] = {};
    // What each pixel showed in the eight phases of the jitter's last cycle (xenos_taa_ps), with the
    // history of the same index.
    static GuestTexture* g_taaRanges[2] = {};
    static uint32_t g_taaBoxIndex = 0;
    static uint32_t g_taaPreviousValid = 0; // boxes written since the last reset (at most RING - 1 used)
    static uint32_t g_taaHistoryIndex = 0;
    struct TaaFramebuffers
    {
        std::unique_ptr<RenderFramebuffer> copy;
        std::unique_ptr<RenderFramebuffer> accumulate[2][TAA_BOX_RING]; // [history 0/1][box slot], with the composite target
    };
    static std::unordered_map<const RenderTexture*, TaaFramebuffers> g_taaFramebuffers;
    // Stencil-aspect views of the G-buffer's depth resolves (TaaView.material; the game's material
    // number in bits 0-2: 1 pedestrian, 2 vehicle, 3 foliage, 4 ground), keyed by the depth texture. Recreated with the
    // resolves on a scale change. Retired into this frame's temporaries and destroyed before the
    // depth image: keeping them until the next scale change destroyed the view after the image.
    struct TaaStencilView
    {
        std::unique_ptr<RenderTextureView> view;
        uint32_t descriptor = 0;
    };
    static std::unordered_map<const RenderTexture*, TaaStencilView> g_taaStencilViews;

    // Framebuffers reference the composite target and history; stencil views reference the depth
    // resolves. Both are released with this frame's temporaries (after its fence) and destroyed
    // before those images. Called from ProcRescale, so the views share the depth resolves' batch
    // even when this frame's composite has not run yet, and from ProcTaa when only the history
    // size changed.
    static void RetireTaaTargets()
    {
        for (auto& [key, framebuffers] : g_taaFramebuffers)
        {
            if (framebuffers.copy != nullptr)
                g_tempFramebuffers[g_frame].push_back(std::move(framebuffers.copy));
            for (auto& slots : framebuffers.accumulate)
                for (auto& accumulate : slots)
                    if (accumulate != nullptr)
                        g_tempFramebuffers[g_frame].push_back(std::move(accumulate));
        }
        g_taaFramebuffers.clear();
        for (auto& [key, stencil] : g_taaStencilViews)
        {
            if (stencil.view != nullptr)
                g_tempTextureViews[g_frame].push_back(std::move(stencil.view));
            if (stencil.descriptor != 0)
                g_tempDescriptors[g_frame].push_back(stencil.descriptor);
        }
        g_taaStencilViews.clear();
    }

    static float RadicalInverse(uint32_t i, uint32_t base)
    {
        float f = 1.0f, result = 0.0f;
        while (i != 0)
        {
            f /= float(base);
            result += f * float(i % base);
            i /= base;
        }
        return result;
    }

    // Inverts a matrix stored as rows (clip = p.x*rows[0] + p.y*rows[1] + p.z*rows[2] + rows[3]);
    // out receives the rows of the inverse (checked against a shear matrix: the cofactor
    // expansion, written for column-major storage, reads back as the row-major inverse here).
    // True when the matrix is invertible.
    static bool InvertRows(const float rows[4][4], double out[4][4])
    {
        double inv[16], det, m[16];
        std::copy_n(&rows[0][0], 16, m);
        inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
        inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
        inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
        inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
        inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
        inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
        inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
        inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
        inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
        inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
        inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
        inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
        inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
        inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
        inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
        inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
        det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
        if (det == 0.0)
            return false;
        det = 1.0 / det;
        double* o = &out[0][0];
        for (uint32_t i = 0; i < 16; i++)
            o[i] = inv[i] * det;
        return true;
    }

    // ---------------------------------------------------------------------------------------
    // Temporal AA (see xenos_taa_ps): after the final composite, accumulate the composite target
    // into a history, reprojected from the scene depth with the matrices the scene draws used.
    // Written back in place, so the resolve and the present pass pick it up unchanged.
    // ---------------------------------------------------------------------------------------
    // The film grain of The Lost and Damned (Display > Noise): its composites (26-29) add noise, new in
    // every frame, before the tone map, and the accumulation averaged it away. So while temporal AA runs
    // the composite draws without it, and the pass puts it on the image it shows, not on the history.
    // With the option off the game draws another composite or a strength of 0, and there is none.
    struct TaaGrain
    {
        GuestTexture* noise = nullptr; // null: no grain
        GuestTexture* luminance;       // the adapted luminance (1x1)
        float offsetX, offsetY;        // NoiseParams.xy
        float strength;                // before the division by the adapted luminance
        float desaturation, gamma;     // deSatContrastGamma.xz
        float colorCorrect[3], colorShift[4];
    };
    static float g_taaGrainStrength = 0.0f; // NoiseParams.z taken out of this frame's composite
    static uint32_t g_taaGrainFrame = ~0u;  // the frame it was taken out in
    // First constant of a grain composite's ToneMapParams, deSatContrastGamma, ColorCorrect, ColorShift
    // and NoiseParams, which follow one another; 0 for any other shader.
    static uint32_t GrainRegister(int32_t postFx)
    {
        return postFx == 26 || postFx == 28 ? 212 : postFx == 27 || postFx == 29 ? 217 : 0;
    }

    struct TaaArgs
    {
        GuestSurface* target;  // the composite's render target (FB0, R16G16B16A16_FLOAT on the host)
        GuestTexture* depth;   // the composite's slot 1 (scene depth resolve)
        TaaView cur, prev;
        float halfPixelX, halfPixelY; // the composite draw's D3D9 half-pixel offset (NDC, see DrawArgs)
        float jitterX, jitterY;       // this frame's jitter, guest pixels (screen x right, y down)
        uint32_t phase;               // its place in the jitter's cycle (0-7)
        bool reset;                   // no history this frame (first frame, scene cut, toggle)
        // Guest pixels from the top-left corner that the composite covers (its viewport within the
        // scissor). The EDRAM surface is square (1280x1280 at the screen's pitch): accumulating all
        // of it shaded and copied 3840x3840 at 4K, 44 % of it rows below the screen.
        uint32_t width, height;
        TaaGrain grain;
    };

    // Layout of the pass's constants (SharedConstants root descriptor; see xenos_taa_ps).
    struct TaaConstants
    {
        float reproject[3][16];     // +0: this frame's clip space -> that of the frames one, two and three back
        float curXScale, curXOffset, curYScale, curYOffset; // +192
        float curZScale, curZOffset;                        // +208
        float clipGamma;       // +216: the variance box half-width in sigmas
        uint32_t unionFrames;  // +220: previous frames in the clip box (0-3; camera still)
        float prevXScale, prevXOffset, prevYScale, prevYOffset; // +224
        float curHalfX, curHalfY, prevHalfX, prevHalfY;          // +240
        float renderScale, historyBlend, velocityReject, flags; // +256
        int32_t width, height;                                   // +272
        float jitterX, jitterY; // +280: this frame's jitter, guest pixels (screen x right, y down)
        uint32_t currentDescriptor, depthDescriptor, historyDescriptor; // +288
        uint32_t stencilDescriptor;      // +300: stencil view of the G-buffer's depth resolve (material numbers)
        uint32_t boxDescriptors[3];      // +304: boxes of the last three frames, newest first
        float dynamicBlend;              // +316: history weight cap on characters and vehicles (< 0: off)
        uint32_t unionFramesMoving;      // +320: the same while the camera moves
        float sharpen;                   // +324: sharpening of the output (0: none)
        uint32_t rangeDescriptor;        // +328: what the jitter's last cycle showed
        float grainStrength;             // +332: film grain on the shown image (0: none), see TaaGrain
        float grainOffsetX, grainOffsetY; // +336
        uint32_t grainDescriptor, luminanceDescriptor; // +344
        float grainColorCorrect[3], grainGamma; // +352
        float grainColorShift[4];        // +368
        float grainDesaturation;         // +384
        uint32_t padding[3];
    };
    static_assert(offsetof(TaaConstants, grainOffsetX) == 336);
    static_assert(offsetof(TaaConstants, grainColorCorrect) == 352);
    static_assert(offsetof(TaaConstants, grainDesaturation) == 384);
    static_assert(offsetof(TaaConstants, rangeDescriptor) == 328);
    static_assert(offsetof(TaaConstants, curXScale) == 192);
    static_assert(offsetof(TaaConstants, prevXScale) == 224);
    static_assert(offsetof(TaaConstants, curHalfX) == 240);
    static_assert(offsetof(TaaConstants, renderScale) == 256);
    static_assert(offsetof(TaaConstants, width) == 272);
    static_assert(offsetof(TaaConstants, currentDescriptor) == 288);
    static_assert(offsetof(TaaConstants, unionFramesMoving) == 320);
    static_assert(offsetof(TaaConstants, boxDescriptors) == 304);

    // Dev builds, live file taa_record "<frames>": reads back the temporal AA pass's inputs (the
    // composite, depth and stencil, the pass's constants) and the image it shows for that many frames in a
    // row and writes them to <debug dir>/taa_record_out/<n>.{color,depth,out,const,time}, tightly packed at the
    // area's size, so resolve variants can be compared offline on the same motion.
    static std::atomic<uint32_t> g_taaRecordRequest = 0;
    struct TaaRecordFrame
    {
        std::unique_ptr<RenderBuffer> color, depth, out;
        float invCurViewProj[16], prevViewProj[16]; // written ahead of the constants, in place of their matrices
        TaaConstants constants;
        double timeMs;
    };
    static std::vector<TaaRecordFrame> g_taaRecordFrames; // render thread
    static uint32_t g_taaRecordLeft = 0, g_taaRecordFlush = 0;

    static void TaaRecord(const TaaConstants& constants, const double inverse[4][4], const TaaView& prev, GuestTexture* current, GuestTexture* depth, GuestSurface* out, uint32_t width, uint32_t height)
    {
        if (const uint32_t request = g_taaRecordRequest.exchange(0); request != 0 && g_taaRecordLeft == 0 && g_taaRecordFlush == 0)
            g_taaRecordLeft = request;
        if (g_taaRecordLeft == 0)
        {
            if (g_taaRecordFlush == 0 || --g_taaRecordFlush != 0)
                return;
            const std::filesystem::path dir = Debug::Live("taa_record_out");
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            for (size_t i = 0; i < g_taaRecordFrames.size(); i++)
            {
                auto& frame = g_taaRecordFrames[i];
                const auto write = [&](const char* name, const void* data, size_t size)
                {
                    if (FILE* f = data != nullptr ? OpenHostFile(dir / fmt::format("{:03}.{}", i, name), "wb") : nullptr)
                    {
                        fwrite(data, 1, size, f);
                        fclose(f);
                    }
                };
                const size_t pixels = size_t(frame.constants.width) * frame.constants.height;
                write("color", frame.color->map(), pixels * 8); frame.color->unmap();
                write("depth", frame.depth->map(), pixels * 8); frame.depth->unmap();
                write("out", frame.out->map(), pixels * 8); frame.out->unmap();
                std::vector<uint8_t> matrices(sizeof(frame.invCurViewProj) + sizeof(frame.prevViewProj) + sizeof(TaaConstants) - sizeof(TaaConstants::reproject));
                memcpy(matrices.data(), frame.invCurViewProj, sizeof(frame.invCurViewProj));
                memcpy(matrices.data() + 64, frame.prevViewProj, sizeof(frame.prevViewProj));
                memcpy(matrices.data() + 128, &frame.constants.curXScale, matrices.size() - 128);
                write("const", matrices.data(), matrices.size());
                write("time", &frame.timeMs, sizeof(double));
            }
            LOGF_IMPL(Utility, "Xenos", "taa_record: {} frames written", g_taaRecordFrames.size());
            g_taaRecordFrames.clear();
            if (FILE* f = OpenHostFile(dir / "done", "w"))
                fclose(f);
            return;
        }

        auto& commandList = g_commandLists[g_frame];
        static std::unique_ptr<RenderShader> s_shader;
        static std::unique_ptr<RenderPipeline> s_pipeline;
        static GuestTexture* s_target = nullptr;
        static std::unique_ptr<RenderFramebuffer> s_framebuffer;
        if (s_pipeline == nullptr)
        {
            s_shader = ::g_device->createShader(g_xenos_taa_record_ps_spirv, sizeof(g_xenos_taa_record_ps_spirv), "shaderMain", RenderShaderFormat::SPIRV);
            RenderGraphicsPipelineDesc desc;
            desc.pipelineLayout = g_pipelineLayout.get();
            desc.vertexShader = g_copyShader.get();
            desc.pixelShader = s_shader.get();
            desc.renderTargetFormat[0] = RenderFormat::R32G32_FLOAT;
            desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
            desc.renderTargetCount = 1;
            s_pipeline = ::g_device->createGraphicsPipeline(desc);
        }
        if (s_target == nullptr || s_target->width != width || s_target->height != height)
        {
            if (s_target != nullptr)
            {
                g_tempFramebuffers[g_frame].push_back(std::move(s_framebuffer));
                g_tempResources[g_frame].push_back(s_target);
            }
            s_target = g_userHeap.AllocPhysical<GuestTexture>(ResourceType::Texture);
            s_target->textureHolder = ::g_device->createTexture(RenderTextureDesc::Texture2D(width, height, 1, RenderFormat::R32G32_FLOAT, RenderTextureFlag::RENDER_TARGET));
            s_target->texture = s_target->textureHolder.get();
            s_target->width = width;
            s_target->height = height;
            s_target->format = RenderFormat::R32G32_FLOAT;
            s_target->viewDimension = RenderTextureViewDimension::TEXTURE_2D;
            s_target->descriptorIndex = g_textureDescriptorAllocator.allocate();
            const RenderTexture* attachments[] = { s_target->texture };
            RenderFramebufferDesc desc;
            desc.colorAttachments = attachments;
            desc.colorAttachmentsCount = 1;
            s_framebuffer = ::g_device->createFramebuffer(desc);
        }
        AddBarrier(depth, RenderTextureLayout::SHADER_READ);
        AddBarrier(s_target, RenderTextureLayout::COLOR_WRITE);
        FlushBarriers();
        commandList->setFramebuffer(s_framebuffer.get());
        g_framebuffer = s_framebuffer.get();
        commandList->setPipeline(s_pipeline.get());
        commandList->setViewports(RenderViewport(0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f));
        commandList->setScissors(RenderRect(0, 0, width, height));
        const uint32_t push[2] = { constants.depthDescriptor, constants.stencilDescriptor };
        commandList->setGraphicsPushConstants(0, push, 0, sizeof(push));
        commandList->drawInstanced(6, 1, 0, 0);

        TaaRecordFrame frame;
        frame.constants = constants;
        std::copy_n(&inverse[0][0], 16, frame.invCurViewProj);
        memcpy(frame.prevViewProj, prev.rows, sizeof(frame.prevViewProj));
        frame.timeMs = double(SDL_GetTicksNS()) / 1e6;
        const RenderBox area(0, 0, int32_t(width), int32_t(height)); // the composite target is larger
        const auto read = [&](GuestBaseTexture* texture, RenderTextureLayout after)
        {
            auto buffer = ::g_device->createBuffer(RenderBufferDesc::ReadbackBuffer(uint64_t(width) * height * RenderFormatSize(texture->format)));
            AddBarrier(texture, RenderTextureLayout::COPY_SOURCE);
            FlushBarriers();
            commandList->copyTextureRegion(RenderTextureCopyLocation::PlacedFootprint(buffer.get(), texture->format, width, height, 1, width, 0),
                RenderTextureCopyLocation::Subresource(texture->texture, 0), 0, 0, 0, &area);
            AddBarrier(texture, after);
            FlushBarriers();
            return buffer;
        };
        frame.color = read(current, RenderTextureLayout::SHADER_READ);
        frame.depth = read(s_target, RenderTextureLayout::SHADER_READ);
        frame.out = read(out, RenderTextureLayout::COLOR_WRITE); // as shown: the history before the sharpening hides what that adds
        g_taaRecordFrames.push_back(std::move(frame));
        if (--g_taaRecordLeft == 0)
            g_taaRecordFlush = NUM_FRAMES + 2;
    }

    static void ProcTaa(const RenderCommand& cmd)
    {
        const auto& args = *reinterpret_cast<const TaaArgs*>(cmd.xenos.args);
        auto& commandList = g_commandLists[g_frame];

        // The matrices must be invertible before anything is drawn (a degenerate view would leave
        // the pass half-recorded otherwise).
        TaaConstants constants = {};
        double inverse[4][4];
        if (!InvertRows(args.cur.rows, inverse))
            return;

        // Per target format (the composite draws into R16G16B16A16_FLOAT; the history and the
        // copy share it): the accumulation into [history, target, box, range] and the copy of the composite.
        static std::unique_ptr<RenderShader> s_shader;
        struct Pipelines
        {
            std::unique_ptr<RenderPipeline> taa, copy;
        };
        static std::unordered_map<RenderFormat, Pipelines> s_pipelines;
        if (s_shader == nullptr)
            s_shader = ::g_device->createShader(g_xenos_taa_ps_spirv, sizeof(g_xenos_taa_ps_spirv), "shaderMain", RenderShaderFormat::SPIRV);
        const RenderFormat format = args.target->format;
        constexpr RenderFormat boxFormat = RenderFormat::R16G16B16A16_UINT;
        constexpr RenderFormat rangeFormat = RenderFormat::R16G16B16A16_UINT;
        auto& pipelines = s_pipelines[format];
        if (pipelines.taa == nullptr)
        {
            RenderGraphicsPipelineDesc desc;
            desc.pipelineLayout = g_pipelineLayout.get();
            desc.vertexShader = g_copyShader.get();
            desc.pixelShader = s_shader.get();
            const RenderFormat formats[] = { format, format, boxFormat, rangeFormat };
            desc.renderTargetCount = uint32_t(std::size(formats));
            for (uint32_t i = 0; i < desc.renderTargetCount; i++)
            {
                desc.renderTargetFormat[i] = formats[i];
                desc.renderTargetBlend[i] = RenderBlendDesc::Copy();
            }
            pipelines.taa = ::g_device->createGraphicsPipeline(desc);

            RenderGraphicsPipelineDesc copyDesc;
            copyDesc.pipelineLayout = g_pipelineLayout.get();
            copyDesc.vertexShader = g_copyShader.get();
            copyDesc.pixelShader = g_copyColorShader.get(); // like video.cpp's g_copyColorPipelines
            copyDesc.renderTargetFormat[0] = format;
            copyDesc.renderTargetBlend[0] = RenderBlendDesc::Copy();
            copyDesc.renderTargetCount = 1;
            pipelines.copy = ::g_device->createGraphicsPipeline(copyDesc);
        }

        const uint32_t width = ScaledSize(args.width, args.target->scale);
        const uint32_t height = ScaledSize(args.height, args.target->scale);
        bool reset = args.reset;
        // Outside the old area the history holds stale pixels: start over when the area changes.
        static uint32_t s_lastWidth = 0, s_lastHeight = 0;
        if (width != s_lastWidth || height != s_lastHeight)
        {
            LOGF_IMPL(Utility, "Xenos", "temporal AA: area {}x{} (surface {}x{})", width, height,
                ScaledSize(args.target->width, args.target->scale), ScaledSize(args.target->height, args.target->scale));
            s_lastWidth = width;
            s_lastHeight = height;
            reset = true;
        }
        if (g_taaHistory[0] == nullptr || g_taaHistory[0]->width != args.width ||
            g_taaHistory[0]->height != args.height || g_taaHistory[0]->scale != args.target->scale ||
            g_taaHistory[0]->format != format)
        {
            const auto release = [](GuestTexture*& texture)
            {
                if (texture != nullptr)
                    g_tempResources[g_frame].push_back(texture);
                texture = nullptr;
            };
            for (GuestTexture*& texture : g_taaHistory)
                release(texture);
            release(g_taaCurrent);
            for (GuestTexture*& texture : g_taaBoxes)
                release(texture);
            for (GuestTexture*& texture : g_taaRanges)
                release(texture);
            g_taaHistoryIndex = 0;
            // Released with this frame's temporaries, after its fence. Destroying the views here
            // was undefined behaviour in the driver, and holding them until the next scale change
            // destroyed them after the depth image.
            RetireTaaTargets();
            auto allocate = [&](RenderFormat textureFormat)
            {
                auto* texture = g_userHeap.AllocPhysical<GuestTexture>(ResourceType::Texture);
                // The composite's area, not the square EDRAM surface (44 % less at 16:9).
                texture->textureHolder = ::g_device->createTexture(RenderTextureDesc::Texture2D(width, height, 1,
                    textureFormat, RenderTextureFlag::RENDER_TARGET));
                texture->texture = texture->textureHolder.get();
                texture->width = args.width;
                texture->height = args.height;
                texture->scale = args.target->scale;
                texture->format = textureFormat;
                texture->viewDimension = RenderTextureViewDimension::TEXTURE_2D;
                texture->descriptorIndex = g_textureDescriptorAllocator.allocate();
                g_textureDescriptorSet->setTexture(texture->descriptorIndex, texture->texture, RenderTextureLayout::SHADER_READ);
                return texture;
            };
            for (GuestTexture*& texture : g_taaHistory)
                texture = allocate(format);
            g_taaCurrent = allocate(format);
            for (GuestTexture*& texture : g_taaBoxes)
                texture = allocate(boxFormat);
            for (GuestTexture*& texture : g_taaRanges)
                texture = allocate(rangeFormat);
            reset = true; // whatever the history held was for another size or format
        }

        const uint32_t historyIndex = g_taaHistoryIndex; // read this frame; written by the other
        GuestTexture* historyNew = g_taaHistory[historyIndex];
        GuestTexture* historyOld = g_taaHistory[historyIndex ^ 1];
        GuestTexture* rangeNew = g_taaRanges[historyIndex];
        GuestTexture* rangeOld = g_taaRanges[historyIndex ^ 1];

        // This frame's box goes into the ring slot after the last one; the three before it are the
        // previous frames (fewer since a reset: a reset starts the union over).
        if (reset)
            g_taaPreviousValid = 0;
        const uint32_t boxIndex = (g_taaBoxIndex + 1) % TAA_BOX_RING;
        GuestTexture* current = g_taaCurrent;
        // Framebuffers keyed by the composite target's texture. The history comes first: the first
        // attachment gives the framebuffer its size, and the target is larger than the area.
        auto& framebuffers = g_taaFramebuffers[args.target->texture];
        if (framebuffers.copy == nullptr)
        {
            const RenderTexture* copyAttachments[] = { current->texture };
            RenderFramebufferDesc desc;
            desc.colorAttachments = copyAttachments;
            desc.colorAttachmentsCount = 1;
            framebuffers.copy = ::g_device->createFramebuffer(desc);
        }
        auto& accumulate = framebuffers.accumulate[historyIndex][boxIndex];
        if (accumulate == nullptr)
        {
            const RenderTexture* taaAttachments[] = { historyNew->texture, args.target->texture, g_taaBoxes[boxIndex]->texture, rangeNew->texture };
            RenderFramebufferDesc desc;
            desc.colorAttachments = taaAttachments;
            desc.colorAttachmentsCount = uint32_t(std::size(taaAttachments));
            accumulate = ::g_device->createFramebuffer(desc);
        }

        // A render target cannot be sampled while it is bound: snapshot the composite output.
        AddBarrier(args.target, RenderTextureLayout::SHADER_READ);
        AddBarrier(current, RenderTextureLayout::COLOR_WRITE);
        FlushBarriers();
        if (g_framebuffer != framebuffers.copy.get())
        {
            commandList->setFramebuffer(framebuffers.copy.get());
            g_framebuffer = framebuffers.copy.get();
        }
        commandList->setPipeline(pipelines.copy.get());
        commandList->setViewports(RenderViewport(0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f));
        commandList->setScissors(RenderRect(0, 0, width, height));
        uint32_t pushConstant = args.target->descriptorIndex;
        commandList->setGraphicsPushConstants(0, &pushConstant, 0, sizeof(pushConstant));
        commandList->drawInstanced(6, 1, 0, 0);
        ProfileDraw("taa", "snapshot", 6);

        constants.curXScale = args.cur.xScale; constants.curXOffset = args.cur.xOffset;
        constants.curYScale = args.cur.yScale; constants.curYOffset = args.cur.yOffset;
        constants.curZScale = args.cur.zScale; constants.curZOffset = args.cur.zOffset;
        constants.prevXScale = args.prev.xScale; constants.prevXOffset = args.prev.xOffset;
        constants.prevYScale = args.prev.yScale; constants.prevYOffset = args.prev.yOffset;
        constants.curHalfX = args.halfPixelX; constants.curHalfY = args.halfPixelY;
        constants.prevHalfX = args.halfPixelX; constants.prevHalfY = args.halfPixelY;
        constants.renderScale = ResolutionScale();
        constants.historyBlend = g_taaHistoryBlend;
        constants.clipGamma = g_taaClipGamma;
        constants.unionFrames = std::min(g_taaUnionFrames, g_taaPreviousValid);
        for (uint32_t i = 0; i < 3; i++)
            constants.boxDescriptors[i] = g_taaBoxes[(boxIndex + TAA_BOX_RING - 1 - i) % TAA_BOX_RING]->descriptorIndex;
        // The matrices of the boxes: slot k of the ring was drawn with s_boxViews[k].
        static float s_boxViews[TAA_BOX_RING][16];
        memcpy(s_boxViews[boxIndex], args.cur.rows, sizeof(s_boxViews[boxIndex]));
        for (uint32_t k = 0; k < 3; k++)
        {
            const float* rows = k == 0 ? &args.prev.rows[0][0] : s_boxViews[(boxIndex + TAA_BOX_RING - 1 - k) % TAA_BOX_RING];
            for (uint32_t row = 0; row < 4; row++)
                for (uint32_t column = 0; column < 4; column++)
                {
                    double sum = 0.0;
                    for (uint32_t i = 0; i < 4; i++)
                        sum += inverse[row][i] * rows[i * 4 + column];
                    constants.reproject[k][row * 4 + column] = float(sum);
                }
        }
        constants.unionFramesMoving = g_taaUnionFramesMoving;
        constants.sharpen = g_taaSharpen;
        constants.rangeDescriptor = rangeOld->descriptorIndex;
        constants.velocityReject = 64.0f;
        if (const TaaGrain& grain = args.grain; grain.noise != nullptr)
        {
            constants.grainStrength = grain.strength;
            constants.grainOffsetX = grain.offsetX;
            constants.grainOffsetY = grain.offsetY;
            constants.grainDescriptor = grain.noise->descriptorIndex;
            constants.luminanceDescriptor = grain.luminance->descriptorIndex;
            std::copy_n(grain.colorCorrect, 3, constants.grainColorCorrect);
            std::copy_n(grain.colorShift, 4, constants.grainColorShift);
            constants.grainGamma = grain.gamma;
            constants.grainDesaturation = grain.desaturation;
            AddBarrier(grain.noise, RenderTextureLayout::SHADER_READ);
            AddBarrier(grain.luminance, RenderTextureLayout::SHADER_READ);
        }
        constants.jitterX = args.jitterX;
        constants.jitterY = args.jitterY;
        constants.flags = float((reset ? 1u : 0u) | (g_taaDebugView == 2 ? 2u : g_taaDebugView == 3 ? 4u : 0u) | (g_taaRange ? 0u : 8u) | (args.phase << 4));
        constants.width = int32_t(width);
        constants.height = int32_t(height);
        constants.currentDescriptor = current->descriptorIndex;
        // The material flags: without the G-buffer's stencil nothing counts as moving on its own.
        GuestTexture* material = args.cur.material != nullptr && args.cur.material->texture != nullptr &&
            args.cur.material->width == args.depth->width && args.cur.material->height == args.depth->height &&
            args.cur.material->scale == args.depth->scale ? args.cur.material : nullptr;
        GuestTexture* flags = material != nullptr ? material : args.depth;
        auto& stencil = g_taaStencilViews[flags->texture];
        if (stencil.view == nullptr)
        {
            RenderTextureViewDesc stencilDesc;
            stencilDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
            stencilDesc.format = flags->format;
            stencilDesc.mipLevels = 1;
            stencilDesc.stencilAspect = true;
            stencil.view = flags->texture->createTextureView(stencilDesc);
            stencil.descriptor = g_textureDescriptorAllocator.allocate();
            g_textureDescriptorSet->setTexture(stencil.descriptor, flags->texture, RenderTextureLayout::SHADER_READ, stencil.view.get());
        }
        constants.stencilDescriptor = stencil.descriptor;
        constants.dynamicBlend = material != nullptr ? g_taaDynamicBlend : -1.0f;
        constants.depthDescriptor = args.depth->descriptorIndex;
        constants.historyDescriptor = historyOld->descriptorIndex;

        AddBarrier(args.target, RenderTextureLayout::COLOR_WRITE);
        AddBarrier(current, RenderTextureLayout::SHADER_READ);
        for (uint32_t i = 0; i < TAA_BOX_RING; i++)
            AddBarrier(g_taaBoxes[i], i == boxIndex ? RenderTextureLayout::COLOR_WRITE : RenderTextureLayout::SHADER_READ);
        AddBarrier(historyOld, RenderTextureLayout::SHADER_READ);
        AddBarrier(historyNew, RenderTextureLayout::COLOR_WRITE);
        AddBarrier(rangeOld, RenderTextureLayout::SHADER_READ);
        AddBarrier(rangeNew, RenderTextureLayout::COLOR_WRITE);
        AddBarrier(args.depth, RenderTextureLayout::SHADER_READ);
        AddBarrier(flags, RenderTextureLayout::SHADER_READ);
        FlushBarriers();
        if (g_framebuffer != accumulate.get())
        {
            commandList->setFramebuffer(accumulate.get());
            g_framebuffer = accumulate.get();
        }
        commandList->setPipeline(pipelines.taa.get());
        commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
        SetRootDescriptor(g_uploadAllocators[g_frame].allocate<false>(&constants, sizeof(constants), 0x100), 2);
        commandList->setViewports(RenderViewport(0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f));
        commandList->setScissors(RenderRect(0, 0, width, height));
        commandList->drawInstanced(6, 1, 0, 0);
        ProfileDraw("taa", "accumulate", 6);
        g_taaHistoryIndex = historyIndex ^ 1;
        g_taaBoxIndex = boxIndex;
        g_taaPreviousValid = std::min(g_taaPreviousValid + 1, TAA_BOX_RING - 1);

        AddBarrier(historyNew, RenderTextureLayout::SHADER_READ);
        FlushBarriers();
        if constexpr (Debug::kEnabled)
            TaaRecord(constants, inverse, args.prev, current, args.depth, args.target, width, height);

        g_dirtyStates.renderTargetAndDepthStencil = true;
        g_dirtyStates.viewport = true;
        g_dirtyStates.pipelineState = true;
        g_dirtyStates.scissorRect = true;
        g_dirtyStates.vertexShaderConstants = true; // the push constants invalidate them (Vulkan)
        g_dirtyStates.pixelShaderConstants = true;
        g_dirtyStates.sharedConstants = true;
        g_dirtyStates.depthBias = true;
    }

    static GuestTexture* GetDepthAsColor(uint32_t address, GuestTexture* depth, uint32_t swizzle, bool unormDepth)
    {
        auto& entry = g_depthAsColor[(uint64_t(address) << 32) | (uint64_t(swizzle) << 1) | (unormDepth ? 1 : 0)];
        if (entry.source != depth)
        {
            entry.source = depth;
            entry.generation = ~0u;
            RenderTextureViewDesc stencilDesc;
            stencilDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
            stencilDesc.format = depth->format;
            stencilDesc.mipLevels = 1;
            stencilDesc.stencilAspect = true;
            entry.stencilView = depth->texture->createTextureView(stencilDesc);
            if (entry.stencilDescriptorIndex == 0)
                entry.stencilDescriptorIndex = g_textureDescriptorAllocator.allocate();
            g_textureDescriptorSet->setTexture(entry.stencilDescriptorIndex, depth->texture, RenderTextureLayout::SHADER_READ, entry.stencilView.get());

            if (entry.texture == nullptr || entry.texture->width != depth->width || entry.texture->height != depth->height)
            {
                auto texture = g_userHeap.AllocPhysical<GuestTexture>(ResourceType::Texture);
                texture->textureHolder = ::g_device->createTexture(RenderTextureDesc::Texture2D(ScaledSize(depth->width, depth->scale), ScaledSize(depth->height, depth->scale), 1,
                    RenderFormat::R8G8B8A8_UNORM, RenderTextureFlag::RENDER_TARGET));
                texture->texture = texture->textureHolder.get();
                texture->width = depth->width;
                texture->height = depth->height;
                texture->scale = depth->scale;
                texture->format = RenderFormat::R8G8B8A8_UNORM;
                texture->viewDimension = RenderTextureViewDimension::TEXTURE_2D;
                RenderTextureViewDesc viewDesc;
                viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
                viewDesc.format = RenderFormat::R8G8B8A8_UNORM;
                viewDesc.mipLevels = 1;
                viewDesc.componentMapping = RenderComponentMapping(ConvertSwizzle(swizzle), ConvertSwizzle(swizzle >> 3),
                    ConvertSwizzle(swizzle >> 6), ConvertSwizzle(swizzle >> 9));
                texture->textureView = texture->texture->createTextureView(viewDesc);
                texture->descriptorIndex = g_textureDescriptorAllocator.allocate();
                g_textureDescriptorSet->setTexture(texture->descriptorIndex, texture->texture, RenderTextureLayout::SHADER_READ, texture->textureView.get());
                texture->AddRef();
                entry.texture = texture; // (a replaced one is leaked: sizes settle once)
                g_depthAsColorDebug[address | 1] = texture;
                LOGF_IMPL(Utility, "Xenos", "depth resolve 0x{:08X} {}x{} fetched as 8888: derived color copy (swizzle 0x{:03X}, {} depth)",
                    address, depth->width, depth->height, swizzle, unormDepth ? "unorm" : "20e4");
            }
        }

        auto region = g_resolveRegions.find(address);
        const uint32_t generation = region != g_resolveRegions.end() ? region->second.generation : 0;
        // Debug: rebuild the derived copy on every fetch, to A/B a stale copy.
        static const bool s_everyFetch = Debug::Get("XENOS_DEPTH_AS_COLOR_EVERY_FRAME") != nullptr;
        if (s_everyFetch)
            entry.generation = ~0u;
        if (generation != entry.generation)
        {
            entry.generation = generation;
            DepthToColorArgs args{ depth, entry.stencilDescriptorIndex | (unormDepth ? 0x80000000u : 0u), entry.texture };
            RenderCommand cmd;
            cmd.type = RenderCommandType::XenosDepthToColor;
            cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
            g_renderQueue.enqueue(cmd);
            ++g_depthAsColorUpdates;
        }
        return entry.texture;
    }

    // Render targets with a mip chain (GTA IV's 256x256 reflection map): the game renders each
    // level separately and resolves it to the fetch constant's mip address (levels stored one
    // after another, padded to 32x32 tiles). Sampling only the base level gave rough surfaces
    // mirror-sharp reflections (a wet look on pavement); compose the levels into one texture.
    // Like the atlases, the chain follows the resolves within the frame: the reflection map is
    // looked up from the frame's first draw on (a fetch constant left from the last frame) but
    // resolved later, before deferred_lighting/23 samples it.
    struct MippedResolve
    {
        GuestTexture* texture = nullptr;
        uint32_t levels = 0;
        uint32_t generations[16]{};
        uint32_t checkpoint = ~0u; // as Atlas::checkpoint
    };
    static std::unordered_map<uint64_t, MippedResolve> g_mippedResolves;
    static std::mutex g_debugMippedMutex;
    static std::unordered_map<uint32_t, std::pair<GuestTexture*, uint32_t>> g_debugMipped; // base address -> texture, levels (framedump "mips")

    static GuestTexture* GetMippedResolve(uint32_t address, uint32_t mipAddress, uint32_t mipMax, uint32_t width, uint32_t height, const TextureFormatInfo& info)
    {
        auto& mipped = g_mippedResolves[(uint64_t(address) << 32) ^ (uint64_t(mipAddress) << 4) ^ mipMax];
        const uint32_t checkpoint = g_composePerFrame ? g_frameIndex : g_resolveEpoch;
        if (mipped.texture != nullptr && mipped.checkpoint == checkpoint)
            return mipped.texture;
        mipped.checkpoint = checkpoint;

        // Levels that have a resolve: 0 at the base address, 1.. at the mip address.
        const ResolveRegion* regions[16]{};
        uint32_t levels = 0;
        uint32_t levelAddress = mipAddress;
        for (uint32_t level = 0; level <= std::min<uint32_t>(mipMax, 15); level++)
        {
            const uint32_t base = level == 0 ? address : levelAddress;
            auto it = g_resolveRegions.find(base);
            if (it == g_resolveRegions.end() || it->second.texture == nullptr ||
                (level > 0 && it->second.texture->format != regions[0]->texture->format))
                break;
            regions[level] = &it->second;
            levels = level + 1;
            if (level > 0)
            {
                const uint32_t w = std::max(1u, width >> level), h = std::max(1u, height >> level);
                levelAddress += ((w + 31) & ~31u) * ((h + 31) & ~31u) * info.bytesPerBlock;
            }
        }
        if (levels < 2)
            return nullptr;

        if (mipped.texture == nullptr || mipped.levels != levels)
        {
            auto texture = g_userHeap.AllocPhysical<GuestTexture>(ResourceType::Texture);
            const float scale = regions[0]->texture->scale;
            texture->textureHolder = ::g_device->createTexture(RenderTextureDesc::Texture2D(ScaledSize(width, scale), ScaledSize(height, scale), levels, regions[0]->texture->format));
            texture->texture = texture->textureHolder.get();
            texture->width = width;
            texture->height = height;
            texture->scale = scale;
            texture->format = regions[0]->texture->format;
            texture->viewDimension = RenderTextureViewDimension::TEXTURE_2D;
            RenderTextureViewDesc viewDesc;
            viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
            viewDesc.format = regions[0]->texture->format;
            viewDesc.mipLevels = levels;
            texture->textureView = texture->texture->createTextureView(viewDesc);
            texture->descriptorIndex = g_textureDescriptorAllocator.allocate();
            g_textureDescriptorSet->setTexture(texture->descriptorIndex, texture->texture, RenderTextureLayout::SHADER_READ, texture->textureView.get());
            texture->AddRef();
            mipped.texture = texture; // (a replaced one is leaked: level counts settle once)
            mipped.levels = levels;
            {
                std::lock_guard lock(g_debugMippedMutex);
                g_debugMipped[address] = { texture, levels };
            }
            std::fill(std::begin(mipped.generations), std::end(mipped.generations), ~0u);
            LOGF_IMPL(Utility, "Xenos", "mipped resolve 0x{:08X} {}x{} with {} levels (mips at 0x{:08X}), descriptor {}", address, width, height, levels, mipAddress, texture->descriptorIndex);
        }

        for (uint32_t level = 0; level < levels; level++)
        {
            if (mipped.generations[level] == regions[level]->generation)
                continue;
            mipped.generations[level] = regions[level]->generation;
            const uint32_t w = std::max(1u, width >> level), h = std::max(1u, height >> level);
            CopyRegionArgs args{ regions[level]->texture, mipped.texture, std::min(regions[level]->width, w), std::min(regions[level]->height, h), 0, 0, level };
            RenderCommand cmd;
            cmd.type = RenderCommandType::XenosCopyRegion;
            cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
            g_renderQueue.enqueue(cmd);
        }
        return mipped.texture;
    }

    static GuestTexture* GetAtlas(uint32_t address, uint32_t width, uint32_t height, bool tiled, const TextureFormatInfo& info)
    {
        if (info.blockSize != 1)
            return nullptr;
        const uint64_t bytes = uint64_t(width) * height * info.bytesPerBlock;
        auto& atlas = g_atlases[(uint64_t(address) << 32) ^ (uint64_t(width) << 16) ^ height ^ (uint64_t(info.format) << 56)];
        const uint32_t checkpoint = g_composePerFrame ? g_frameIndex : g_resolveEpoch;
        if (atlas.checkpoint == checkpoint)
            return atlas.texture;
        atlas.checkpoint = checkpoint;

        for (auto& [base, region] : g_resolveRegions)
        {
            if (base < address || base >= address + bytes || region.destPitch != width ||
                region.bytesPerPixel != info.bytesPerBlock || region.texture == nullptr || region.texture->format != info.format)
                continue;
            auto& copied = atlas.copiedGenerations[base];
            if (copied == region.generation && atlas.texture != nullptr)
                continue;

            auto position = atlas.positions.find(base);
            if (position == atlas.positions.end())
            {
                uint32_t x = 0, y = 0;
                if (!AtlasPosition(base - address, width, height, info.bytesPerBlock, tiled, x, y))
                    x = y = ~0u;
                position = atlas.positions.emplace(base, std::make_pair(x, y)).first;
                LOGF_IMPL(Utility, "Xenos", "atlas 0x{:08X} {}x{}: resolve 0x{:08X} ({}x{}) at ({}, {})", address, width, height, base,
                    region.width, region.height, int32_t(x), int32_t(y));
            }
            const auto [x, y] = position->second;
            if (x == ~0u)
                continue;

            if (atlas.texture == nullptr)
            {
                auto texture = g_userHeap.AllocPhysical<GuestTexture>(ResourceType::Texture);
                texture->textureHolder = ::g_device->createTexture(RenderTextureDesc::Texture2D(ScaledSize(width, region.texture->scale), ScaledSize(height, region.texture->scale), 1, info.format));
                texture->texture = texture->textureHolder.get();
                texture->width = width;
                texture->height = height;
                texture->scale = region.texture->scale;
                texture->format = info.format;
                texture->viewDimension = RenderTextureViewDimension::TEXTURE_2D;
                RenderTextureViewDesc viewDesc;
                viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
                viewDesc.format = info.format;
                viewDesc.mipLevels = 1;
                texture->textureView = texture->texture->createTextureView(viewDesc);
                texture->descriptorIndex = g_textureDescriptorAllocator.allocate();
                g_textureDescriptorSet->setTexture(texture->descriptorIndex, texture->texture, RenderTextureLayout::SHADER_READ, texture->textureView.get());
                texture->AddRef();
                atlas.texture = texture;
            }

            copied = region.generation;
            CopyRegionArgs args{ region.texture, atlas.texture, std::min(region.width, width - x), std::min(region.height, height - y), x, y };
            RenderCommand cmd;
            cmd.type = RenderCommandType::XenosCopyRegion;
            cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
            g_renderQueue.enqueue(cmd);
            ++g_atlasCopies;
        }
        return atlas.texture;
    }

    // RELIBERTY_XENOS_TEXTURE_LOG: one line per texture upload and per change the cache missed.
    //   new      first use of this fetch constant (an upload)
    //   changed  the content changed in place and was uploaded again; `age` is the number of
    //            frames since the first upload, `by` what noticed (the per-frame sparse samples,
    //            or the full hash, which large textures get only every 16th frame)
    //   missed   the data the cache does not check changed (base level past 256 KB, mip levels):
    //            the old upload stays on screen
    // `zero` is the share of zero bytes in the checked part (memory not filled yet shows as ~100).
    // Bytes of a stored level that its texels really use. Levels are laid out padded to 32x32
    // blocks, but the padding past the last used block may belong to another allocation (a 64x64
    // DXT1 texture's 32x32 mip uses 0.5 KB of an 8 KB layout), so the texture log must not hash it.
    static size_t TextureLevelExtent(uint32_t blocksX, uint32_t blocksY, uint32_t pitchBlocks, uint32_t bytesPerBlock, bool tiled)
    {
        if (blocksX == 0 || blocksY == 0)
            return 0;
        if (!tiled)
            return (size_t(blocksY - 1) * pitchBlocks + blocksX) * bytesPerBlock;
        static std::unordered_map<uint64_t, size_t> s_extents;
        auto [it, inserted] = s_extents.try_emplace((uint64_t(blocksX) << 40) ^ (uint64_t(blocksY) << 20) ^ (uint64_t(pitchBlocks) << 4) ^ bytesPerBlock);
        if (inserted)
        {
            const uint32_t log2Bpp = std::countr_zero(bytesPerBlock);
            uint32_t last = 0;
            for (uint32_t y = 0; y < blocksY; y++)
            {
                const uint32_t rowOffset = TiledOffset2DOuter(y, pitchBlocks, log2Bpp);
                for (uint32_t x = 0; x < blocksX; x++)
                    last = std::max(last, TiledOffset2DInner(x, y, log2Bpp, rowOffset) >> log2Bpp);
            }
            it->second = (size_t(last) + 1) * bytesPerBlock;
        }
        return it->second;
    }

    // RELIBERTY_XENOS_DRAW_WATCH=<hex address>[,...] (or the live file `draw_watch` holding the
    // same list, looked at every 32 frames): one `watch f<n>:` line per frame counting the draws
    // that use one of these guest addresses (inside a vertex stream or the index buffer, or the base
    // or mip address of a texture the pixel shader samples): issued by the guest, drawn, and dropped
    // by path. Watched textures also get texlog lines. Tells "the game did not issue it" from "the
    // bridge drew it wrong" for an object that shows late (issue #32).
    // RELIBERTY_XENOS_DRAW_DIFF: one `drawdiff f<n>:` line per frame with the draw count and how
    // many draw signatures (first stream, index buffer, count, first texture) came and went
    // since the previous frame, the first 12 (or <n> with =<n>) of each listed with their addresses: with the camera
    // held still, an object popping in shows up as its draws.
    enum class DrawDrop : uint8_t { Drawn, NoShader, NoLayout, Restore, Stream, Rect, Debug, Dedup, Count };
    static constexpr const char* kDrawDropNames[] = { "drawn", "noshader", "nolayout", "restore", "stream", "rect", "debug", "dedup" };

    struct DrawSignature
    {
        uint32_t stream = 0, index = 0, count = 0, texture = 0, vs = 0, ps = 0;
        // With RELIBERTY_STREAM_TRACE: the object's distance to the render camera (gWorld
        // translation, VS c3.xyz of the gta_* shaders) and its fade (globalScalars.x, PS c39).
        float distance = -1.0f, fade = -1.0f;
        uint32_t colorControl = 0;
        // Not the shaders: immediate microcode comes from a ring at a new address every frame.
        uint64_t Key() const { return XXH3_64bits(this, offsetof(DrawSignature, vs)); }
    };

    struct DrawWatch
    {
        bool diff = false;
        uint32_t diffListed = 12;
        std::vector<uint32_t> addresses;
        uint32_t counts[size_t(DrawDrop::Count)]{};
        uint32_t draws = 0;
        std::unordered_map<uint64_t, DrawSignature> current, previous;
    };
    static DrawWatch g_drawWatch;
    static bool g_drawWatchActive = false;

    static void DrawWatchParse(const char* text)
    {
        g_drawWatch.addresses.clear();
        for (const char* p = text; p != nullptr && *p != 0;)
        {
            char* end = nullptr;
            const unsigned long v = strtoul(p, &end, 16);
            if (end == p)
            {
                ++p;
                continue;
            }
            if (v != 0)
                g_drawWatch.addresses.push_back(uint32_t(v));
            p = end;
        }
        g_drawWatchActive = g_drawWatch.diff || !g_drawWatch.addresses.empty();
    }

    static bool DrawWatchTexture(uint32_t address)
    {
        if (!g_drawWatchActive)
            return false;
        for (uint32_t a : g_drawWatch.addresses)
            if (a == address)
                return true;
        return false;
    }

    // On with the switch, or while the live file `texture_log` exists (looked at every 32 frames),
    // so it can be turned on in a running game.
    static bool TextureLogEnabled()
    {
        if (!Debug::kEnabled)
            return false;
        static const bool s_switch = Debug::Get("XENOS_TEXTURE_LOG") != nullptr;
        static bool s_live = false;
        static uint32_t s_checkedFrame = ~0u;
        if (!s_switch && g_frameIndex != s_checkedFrame && (g_frameIndex % 32) == 0)
        {
            s_checkedFrame = g_frameIndex;
            std::error_code ec;
            const bool live = Debug::LiveExists("texture_log");
            if (live != s_live)
                LOGF_IMPL(Utility, "Xenos", "texlog f{} t{} {}", g_frameIndex, SDL_GetTicks(), live ? "on" : "off");
            s_live = live;
        }
        return s_switch || s_live;
    }

    static void TextureLog(const char* what, const CachedTexture& cached, uint32_t slot, uint32_t address, uint32_t mipAddress, uint32_t width, uint32_t height,
        uint32_t format, uint32_t mipLevels, size_t sourceSize, const char* by, const uint8_t* source, size_t checkedSize)
    {
        size_t zeros = 0;
        for (size_t i = 0; i < checkedSize; i++)
            zeros += source[i] == 0;
        LOGF_IMPL(Utility, "Xenos", "texlog f{} t{} {} 0x{:08X} {}x{} fmt {} levels {} {} KB age {} uploads {} zero {}% by {} slot {} mips 0x{:08X}",
            g_frameIndex, SDL_GetTicks(), what, address, width, height, format, mipLevels, sourceSize >> 10,
            cached.texture != nullptr ? g_frameIndex - cached.firstUploadFrame : 0, cached.uploads,
            checkedSize != 0 ? zeros * 100 / checkedSize : 0, by, slot, mipLevels > 1 ? mipAddress : 0);
    }

    static GuestTexture* GetTextureUncached(uint32_t slot)
    {
        uint32_t fetch[6];
        for (uint32_t i = 0; i < 6; i++)
            fetch[i] = Reg(SHADER_CONSTANT_FETCH + slot * 6 + i);
        if ((fetch[0] & 3) != 2) // not a texture fetch constant
            return nullptr;

        const uint32_t address = fetch[1] & 0x1FFFF000;
        if (TraceFrame())
        {
            // Fetches of render-target memory (resolve destinations and what overlaps them).
            const bool resolved = g_resolveByAddress.count(address) != 0;
            bool inRegion = resolved;
            const uint32_t fetchWidth = (fetch[2] & 0x1FFF) + 1, fetchHeight = ((fetch[2] >> 13) & 0x1FFF) + 1;
            for (auto& [base, region] : g_resolveRegions)
                inRegion |= base >= address && base < address + fetchWidth * fetchHeight * 4;
            if (inRegion)
                LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} fetch slot {} 0x{:08X} {}x{} format {} dim {} tiled {} resolved {} rt edram 0x{:X} fmt {} pitch {}",
                    g_frameIndex, g_draws.load(), slot, address, fetchWidth, fetchHeight, fetch[1] & 0x3F, (fetch[5] >> 9) & 3, (fetch[0] >> 31) & 1,
                    resolved, Reg(RB_COLOR_INFO) & 0xFFF, (Reg(RB_COLOR_INFO) >> 16) & 0xF, Reg(RB_SURFACE_INFO) & 0x3FFF);
        }
        if (auto carried = g_carriedResolves.find(address); carried != g_carriedResolves.end() &&
            (fetch[2] & 0x1FFF) + 1 == carried->second->width && ((fetch[2] >> 13) & 0x1FFF) + 1 == carried->second->height)
        {
            return carried->second;
        }
        if (auto it = g_resolveByAddress.find(address); it != g_resolveByAddress.end())
        {
            GuestTexture* full = it->second;
            const uint32_t fetchWidth = (fetch[2] & 0x1FFF) + 1;
            const uint32_t fetchHeight = ((fetch[2] >> 13) & 0x1FFF) + 1;
            // Depth resolve fetched as k_8_8_8_8 (6) or k_8_8_8_8_A (14): the raw EDRAM word bytes.
            static const bool s_noDepthAsColor = Debug::Get("XENOS_NO_DEPTH_AS_COLOR") != nullptr;
            const uint32_t fetchFormat = fetch[1] & 0x3F;
            if (!s_noDepthAsColor && full != nullptr && RenderFormatIsDepth(full->format) && (fetchFormat == 6 || fetchFormat == 14))
            {
                auto region = g_resolveRegions.find(address);
                const bool unormDepth = region != g_resolveRegions.end() && region->second.depthUnorm;
                return GetDepthAsColor(address, full, (fetch[3] >> 1) & 0xFFF, unormDepth);
            }
            // Debug (RELIBERTY_XENOS_SHADOW_STENCIL=1): when a depth resolve is fetched as depth (the
            // shadow map conversion pass), also keep a depth-as-color copy so the stencil left by the
            // caster passes can be dumped (`echo <address>1 > <debug dir>/screenshot`, R = stencil).
            static const bool s_shadowStencil = Debug::Get("XENOS_SHADOW_STENCIL") != nullptr;
            if ((s_shadowStencil || g_xenosCaptureActive.load(std::memory_order_relaxed)) && full != nullptr && RenderFormatIsDepth(full->format) && (fetchFormat == 22 || fetchFormat == 23))
            {
                auto region = g_resolveRegions.find(address);
                const bool unormDepth = region != g_resolveRegions.end() && region->second.depthUnorm;
                GetDepthAsColor(address, full, 0x688, unormDepth);
            }
            static const bool s_noResolveMips = Debug::Get("XENOS_NO_RESOLVE_MIPS") != nullptr;
            const uint32_t mipMax = (fetch[4] >> 6) & 0xF, mipAddress = fetch[5] & 0x1FFFF000;
            TextureFormatInfo mipInfo;
            if (!s_noResolveMips && full != nullptr && mipMax > 0 && mipAddress != 0 && ((fetch[5] >> 9) & 3) == 1 &&
                !RenderFormatIsDepth(full->format) && GetTextureFormat(fetch[1] & 0x3F, mipInfo) && mipInfo.blockSize == 1)
            {
                if (GuestTexture* mipped = GetMippedResolve(address, mipAddress, mipMax, fetchWidth, fetchHeight, mipInfo))
                    return mipped;
            }
            if (full != nullptr && ((fetch[5] >> 9) & 3) == 1 && !RenderFormatIsDepth(full->format) &&
                fetchWidth <= full->width && fetchHeight <= full->height && (fetchWidth < full->width || fetchHeight < full->height))
            {
                return GetCroppedResolve(address, full, fetchWidth, fetchHeight);
            }
            TextureFormatInfo atlasInfo;
            if (full != nullptr && (fetchWidth > full->width || fetchHeight > full->height) &&
                GetTextureFormat(fetch[1] & 0x3F, atlasInfo))
            {
                if (GuestTexture* atlas = GetAtlas(address, fetchWidth, fetchHeight, (fetch[0] >> 31) & 1, atlasInfo))
                    return atlas;
            }
            return full;
        }

        const uint32_t dimension = (fetch[5] >> 9) & 3;
        const uint32_t format = fetch[1] & 0x3F;
        TextureFormatInfo info;
        if (dimension != 1 || address == 0 || !GetTextureFormat(format, info))
        {
            ++g_unsupportedTextures;
            static std::unordered_set<uint32_t> s_reported;
            const uint32_t reason = (dimension << 8) | format;
            if (g_debug && s_reported.insert(reason).second && s_reported.size() < 40)
                LOGF_IMPL(Utility, "Xenos", "unsupported texture: slot {} dimension {} format {} address 0x{:08X} fetch {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
                    slot, dimension, format, address, fetch[0], fetch[1], fetch[2], fetch[3], fetch[4], fetch[5]);
            return nullptr;
        }

        const uint32_t width = (fetch[2] & 0x1FFF) + 1;
        const uint32_t height = ((fetch[2] >> 13) & 0x1FFF) + 1;
        const bool tiled = (fetch[0] >> 31) & 1;
        const uint32_t pitchTexels = ((fetch[0] >> 22) & 0x1FF) * 32;
        const uint32_t endian = (fetch[1] >> 6) & 3;
        const uint32_t swizzle = (fetch[3] >> 1) & 0xFFF;

        const uint32_t blocksX = (width + info.blockSize - 1) / info.blockSize;
        const uint32_t blocksY = (height + info.blockSize - 1) / info.blockSize;
        const uint32_t pitchBlocks = std::max((std::max(pitchTexels, width) + info.blockSize - 1) / info.blockSize, blocksX);
        const uint32_t alignedPitch = (pitchBlocks + 31) & ~31u;
        const uint32_t alignedRows = (blocksY + 31) & ~31u;
        const size_t sourceSize = size_t(alignedPitch) * alignedRows * info.bytesPerBlock;
        const size_t outputSize = size_t(blocksX) * blocksY * info.bytesPerBlock;
        if (dimension == 1)
        {
            if (GuestTexture* atlas = GetAtlas(address, width, height, tiled, info))
                return atlas;
        }
        if (sourceSize > 0x4000000 || outputSize > 0xF00000)
        {
            ++g_unsupportedTextures;
            if (g_debug)
            {
                static std::unordered_set<uint32_t> s_reportedLarge;
                if (s_reportedLarge.insert(address).second)
                    LOGF_IMPL(Utility, "Xenos", "texture too large: {}x{} format {} address 0x{:08X} tiled {} fetch {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
                        width, height, format, address, tiled, fetch[0], fetch[1], fetch[2], fetch[3], fetch[4], fetch[5]);
            }
            return nullptr;
        }

        // Mip levels (Xenos fetch constant: dword 4 bits 6-9 max level, dword 5 mip address). Levels
        // above the packed tail (16 texels and below share one tile) are stored one after another at
        // the mip address, each padded to 32x32 blocks, with power-of-two level sizes.
        static const bool s_noTextureMips = Debug::Get("XENOS_NO_TEXTURE_MIPS") != nullptr;
        const uint32_t mipAddress = fetch[5] & 0x1FFFF000;
        uint32_t mipLevels = 1;
        if (!s_noTextureMips && dimension == 1 && mipAddress != 0)
        {
            const uint32_t mipMax = (fetch[4] >> 6) & 0xF;
            while (mipLevels <= mipMax && mipLevels < 14 &&
                std::min(std::max(1u, width >> mipLevels), std::max(1u, height >> mipLevels)) > 16)
                ++mipLevels;
        }
        const uint32_t keyWords[6] = { fetch[0], fetch[1], fetch[2], fetch[3], mipAddress, mipLevels };
        const uint64_t key = XXH3_64bits(keyWords, sizeof(keyWords));
        auto& cached = g_textureCache[key];
        cached.lastUsedFrame = g_frameIndex;
        if (cached.texture != nullptr && cached.checkedFrame == g_frameIndex)
            return cached.texture;

        const uint8_t* source = g_memory.base + GpuCP::GpuToGuest(address);
        cached.checkedFrame = g_frameIndex;

        // RELIBERTY_XENOS_TEXTURE_LOG: what the content check below does not look at (the base
        // level past its first 256 KB and every mip level) is hashed as well, every frame, to
        // find textures the game changed there while the cache kept the old upload (issue #7).
        const bool textureLog = TextureLogEnabled() || DrawWatchTexture(address);
        uint64_t logTailHash = 0, logMipHash = 0;
        if (textureLog)
        {
            const size_t checked = std::min<size_t>(sourceSize, 0x40000);
            const size_t used = std::min(sourceSize, TextureLevelExtent(blocksX, blocksY, alignedPitch, info.bytesPerBlock, tiled));
            if (used > checked)
                logTailHash = XXH3_64bits(source + checked, used - checked);
            const uint8_t* levelSource = g_memory.base + GpuCP::GpuToGuest(mipAddress);
            for (uint32_t level = 1; level < mipLevels; level++)
            {
                // (The layout of the upload loop below.)
                const uint32_t levelWidth = std::max(1u, width >> level), levelHeight = std::max(1u, height >> level);
                const uint32_t storageWidth = std::max(1u, std::bit_ceil(width) >> level), storageHeight = std::max(1u, std::bit_ceil(height) >> level);
                const uint32_t levelPitch = (((storageWidth + info.blockSize - 1) / info.blockSize) + 31) & ~31u;
                const uint32_t levelRows = (((storageHeight + info.blockSize - 1) / info.blockSize) + 31) & ~31u;
                const size_t levelUsed = TextureLevelExtent((levelWidth + info.blockSize - 1) / info.blockSize,
                    (levelHeight + info.blockSize - 1) / info.blockSize, levelPitch, info.bytesPerBlock, tiled);
                logMipHash = XXH3_64bits_withSeed(levelSource, levelUsed, logMipHash);
                levelSource += size_t(levelPitch) * levelRows * info.bytesPerBlock;
            }
        }
        // Content check. Hashing every texture in view every frame cost ~6% of the CP thread, and
        // textures rarely change in place: large ones get a sparse check (64 spread samples, which
        // catches streaming reusing the memory for a new texture) every frame and the full hash
        // every 16th frame, staggered by key.
        static const bool s_fullTextureHash = Debug::Get("XENOS_FULL_TEXTURE_HASH") != nullptr;
        const size_t hashedSize = std::min<size_t>(sourceSize, 0x40000);
        constexpr size_t kSampleSize = 64, kSamples = 64;
        uint64_t sparse = 0;
        if (hashedSize > kSampleSize * kSamples * 4)
        {
            uint8_t samples[kSampleSize * kSamples];
            const size_t step = (hashedSize - kSampleSize) / (kSamples - 1);
            for (size_t i = 0; i < kSamples; i++)
                memcpy(samples + i * kSampleSize, source + i * step, kSampleSize);
            sparse = XXH3_64bits(samples, sizeof(samples));
        }
        // Vertex textures (fetch constants 16+: vehicle damage maps, water heights) are small data
        // the CPU rewrites in place a few texels at a time, which the sparse samples miss: a hit
        // car drew with stale damage data for up to 16 frames. Always hash them fully.
        const bool fullCheck = cached.texture == nullptr || sparse == 0 || s_fullTextureHash || slot >= 16 ||
            ((g_frameIndex + uint32_t(key)) % 16) == 0 || sparse != cached.sparseHash;
        const bool sparseChanged = cached.texture != nullptr && sparse != cached.sparseHash;
        const uint64_t hash = fullCheck ? (XXH3_64bits(source, hashedSize) ^ sourceSize) : cached.contentHash;
        if (fullCheck)
            cached.sparseHash = sparse;
        if (cached.texture != nullptr && cached.contentHash == hash)
        {
            // Unchanged as far as the cache looks (or not looked at this frame).
            if (textureLog && (logTailHash != cached.logTailHash || logMipHash != cached.logMipHash))
            {
                // (A texture uploaded while the log was off has no hashes yet: nothing to compare.)
                if (cached.logHashed)
                    TextureLog("missed", cached, slot, address, mipAddress, width, height, format, mipLevels, sourceSize,
                        logTailHash != cached.logTailHash ? (logMipHash != cached.logMipHash ? "tail+mips" : "tail") : "mips", source, hashedSize);
                cached.logTailHash = logTailHash;
                cached.logMipHash = logMipHash;
            }
            cached.logHashed = textureLog;
            return cached.texture;
        }
        if (textureLog)
        {
            if (cached.texture == nullptr)
                cached.firstUploadFrame = g_frameIndex;
            TextureLog(cached.texture == nullptr ? "new" : "changed", cached, slot, address, mipAddress, width, height, format, mipLevels, sourceSize,
                cached.texture == nullptr ? "first use" : sparseChanged ? "sparse samples" : "full hash", source, hashedSize);
            cached.logTailHash = logTailHash;
            cached.logMipHash = logMipHash;
            ++cached.uploads;
        }
        cached.logHashed = textureLog;
        cached.contentHash = hash;

        if (cached.texture == nullptr)
        {
            auto texture = g_userHeap.AllocPhysical<GuestTexture>(ResourceType::Texture);
            texture->textureHolder = ::g_device->createTexture(RenderTextureDesc::Texture2D(width, height, mipLevels, info.format));
            texture->texture = texture->textureHolder.get();
            texture->width = width;
            texture->height = height;
            texture->format = info.format;
            texture->viewDimension = RenderTextureViewDimension::TEXTURE_2D;
            RenderTextureViewDesc viewDesc;
            viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
            viewDesc.format = info.format;
            viewDesc.mipLevels = mipLevels;
            viewDesc.componentMapping = RenderComponentMapping(ConvertSwizzle(swizzle), ConvertSwizzle(swizzle >> 3),
                ConvertSwizzle(swizzle >> 6), ConvertSwizzle(swizzle >> 9));
            texture->textureView = texture->texture->createTextureView(viewDesc);
            texture->descriptorIndex = g_textureDescriptorAllocator.allocate();
            g_textureDescriptorSet->setTexture(texture->descriptorIndex, texture->texture, RenderTextureLayout::SHADER_READ, texture->textureView.get());
            texture->AddRef();
            cached.texture = texture;
        }

        // Untile into a linear copy (in the intermediary allocator, alive until the frame ends).
        std::vector<uint8_t> swapped(source, source + sourceSize);
        EndianSwap(swapped.data(), swapped.size(), endian);
        uint8_t* output = reinterpret_cast<uint8_t*>(g_intermediaryUploadAllocator.allocate(swapped.data(), uint32_t(outputSize)));
        const uint32_t log2Bpp = std::countr_zero(info.bytesPerBlock);
        for (uint32_t y = 0; y < blocksY; y++)
        {
            uint8_t* row = output + size_t(y) * blocksX * info.bytesPerBlock;
            if (tiled)
            {
                const uint32_t rowOffset = TiledOffset2DOuter(y, alignedPitch, log2Bpp);
                for (uint32_t x = 0; x < blocksX; x++)
                {
                    const uint32_t offset = TiledOffset2DInner(x, y, log2Bpp, rowOffset) >> log2Bpp;
                    if ((size_t(offset) + 1) * info.bytesPerBlock <= swapped.size())
                        memcpy(row + x * info.bytesPerBlock, swapped.data() + size_t(offset) * info.bytesPerBlock, info.bytesPerBlock);
                }
            }
            else
            {
                memcpy(row, swapped.data() + size_t(y) * alignedPitch * info.bytesPerBlock, size_t(blocksX) * info.bytesPerBlock);
            }
        }

        if (g_debug && g_textureUploads < 12)
        {
            LOGF_IMPL(Utility, "Xenos", "texture slot {} addr 0x{:08X} fmt {} {}x{} tiled {} pitch {} endian {} swizzle 0x{:03X} fetch {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} first bytes {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X}",
                slot, address, format, width, height, tiled, pitchTexels, endian, swizzle, fetch[0], fetch[1], fetch[2], fetch[3], fetch[4], fetch[5],
                output[0], output[1], output[2], output[3], output[4], output[5], output[6], output[7]);
        }

        UploadArgs args{ cached.texture, output, uint32_t(outputSize), blocksX * info.blockSize };
        RenderCommand cmd;
        cmd.type = RenderCommandType::XenosUploadTexture;
        cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
        g_renderQueue.enqueue(cmd);
        ++g_textureUploads;

        // Mip levels 1.. from the mip address.
        size_t levelOffset = 0;
        for (uint32_t level = 1; level < mipLevels; level++)
        {
            const uint32_t levelWidth = std::max(1u, width >> level), levelHeight = std::max(1u, height >> level);
            const uint32_t storageWidth = std::max(1u, std::bit_ceil(width) >> level), storageHeight = std::max(1u, std::bit_ceil(height) >> level);
            const uint32_t levelBlocksX = (levelWidth + info.blockSize - 1) / info.blockSize;
            const uint32_t levelBlocksY = (levelHeight + info.blockSize - 1) / info.blockSize;
            const uint32_t levelPitch = (((storageWidth + info.blockSize - 1) / info.blockSize) + 31) & ~31u;
            const uint32_t levelRows = (((storageHeight + info.blockSize - 1) / info.blockSize) + 31) & ~31u;
            const size_t levelSize = size_t(levelPitch) * levelRows * info.bytesPerBlock;
            const uint8_t* levelSource = g_memory.base + GpuCP::GpuToGuest(mipAddress) + levelOffset;
            levelOffset += levelSize;

            std::vector<uint8_t> levelSwapped(levelSource, levelSource + levelSize);
            EndianSwap(levelSwapped.data(), levelSwapped.size(), endian);
            const size_t levelOutputSize = size_t(levelBlocksX) * levelBlocksY * info.bytesPerBlock;
            auto* levelOutput = reinterpret_cast<uint8_t*>(g_intermediaryUploadAllocator.allocate(uint32_t(levelOutputSize)));
            for (uint32_t y = 0; y < levelBlocksY; y++)
            {
                uint8_t* row = levelOutput + size_t(y) * levelBlocksX * info.bytesPerBlock;
                if (tiled)
                {
                    const uint32_t rowOffset = TiledOffset2DOuter(y, levelPitch, log2Bpp);
                    for (uint32_t x = 0; x < levelBlocksX; x++)
                    {
                        const uint32_t offset = TiledOffset2DInner(x, y, log2Bpp, rowOffset) >> log2Bpp;
                        if ((size_t(offset) + 1) * info.bytesPerBlock <= levelSwapped.size())
                            memcpy(row + x * info.bytesPerBlock, levelSwapped.data() + size_t(offset) * info.bytesPerBlock, info.bytesPerBlock);
                    }
                }
                else
                {
                    memcpy(row, levelSwapped.data() + size_t(y) * levelPitch * info.bytesPerBlock, size_t(levelBlocksX) * info.bytesPerBlock);
                }
            }
            UploadArgs levelArgs{ cached.texture, levelOutput, uint32_t(levelOutputSize), levelBlocksX * info.blockSize, level, levelWidth, levelHeight };
            RenderCommand levelCmd;
            levelCmd.type = RenderCommandType::XenosUploadTexture;
            levelCmd.xenos.args = g_intermediaryUploadAllocator.allocate(&levelArgs, sizeof(levelArgs));
            g_renderQueue.enqueue(levelCmd);
        }
        return cached.texture;
    }

    // The fetch words of one slot stay put for long runs of draws (empty slots, and a material
    // shared by the props draw distance pulls in). Remember the lookup for this frame. A resolve
    // can make the same words fetch a new texture, so the memo also carries g_resolveEpoch.
    struct TextureSlotMemo
    {
        uint32_t fetch[6]{};
        GuestTexture* texture = nullptr;
        uint32_t frame = ~0u;
        uint32_t epoch = ~0u;
    };
    static TextureSlotMemo g_textureSlotMemo[20]{};

    static GuestTexture* GetTexture(uint32_t slot)
    {
        uint32_t fetch[6];
        for (uint32_t i = 0; i < 6; i++)
            fetch[i] = Reg(SHADER_CONSTANT_FETCH + slot * 6 + i);
        // Traced frames log every bind, so they take the full lookup. The range list is fixed at
        // startup; the live `trace` file sets g_traceThisFrame for one frame.
        static const bool s_traceRanges = Debug::Get("XENOS_TRACE_FRAMES") != nullptr;
        auto& memo = g_textureSlotMemo[slot];
        // A capture also asks GetTexture to keep a depth-as-color copy of the shadow map.
        if (!g_traceThisFrame && !s_traceRanges && !g_xenosCaptureActive.load(std::memory_order_relaxed) &&
            memo.frame == g_frameIndex && memo.epoch == g_resolveEpoch &&
            memcmp(memo.fetch, fetch, sizeof(fetch)) == 0)
            return memo.texture;
        GuestTexture* texture = GetTextureUncached(slot);
        memcpy(memo.fetch, fetch, sizeof(fetch));
        memo.texture = texture;
        memo.frame = g_frameIndex;
        memo.epoch = g_resolveEpoch;
        return texture;
    }

    // Texture bound to each slot as far as the renderer knows. video.cpp's BeginCommandList resets
    // every slot to the null texture at the start of a frame, so the present path resets this too
    // (to a sentinel): a texture kept across frames, e.g. the reflection paraboloid in slot 6 while
    // the camera stands still, was otherwise "already bound" and sampled as black.
    static GuestTexture* g_boundTextures[20]{};

    static void BindTextures()
    {
        // Fetch constants 0-15 (pixel shaders) and 16-19 (vertex shader samplers 0-3, e.g. the
        // vehicle damage texture; XenosRecomp gives them their own descriptor slots).
        auto& s_bound = g_boundTextures;
        static uint32_t s_vertexSamplerWords[4][3]{};
        for (uint32_t slot = 16; slot < 20; slot++)
        {
            const uint32_t data0 = Reg(SHADER_CONSTANT_FETCH + slot * 6), data3 = Reg(SHADER_CONSTANT_FETCH + slot * 6 + 3), data5 = Reg(SHADER_CONSTANT_FETCH + slot * 6 + 5);
            auto& words = s_vertexSamplerWords[slot - 16];
            if ((data0 & 3) == 2 && (words[0] != data0 || words[1] != data3 || words[2] != data5))
            {
                words[0] = data0;
                words[1] = data3;
                words[2] = data5;
                RenderCommand cmd;
                cmd.type = RenderCommandType::SetSamplerState;
                cmd.setSamplerState.index = slot;
                cmd.setSamplerState.data0 = data0;
                cmd.setSamplerState.data3 = data3;
                cmd.setSamplerState.data5 = data5;
                g_renderQueue.enqueue(cmd);
            }
        }
        for (uint32_t slot = 0; slot < 20; slot++)
        {
            if (TraceFrame())
            {
                uint32_t f[6];
                for (uint32_t i = 0; i < 6; i++)
                    f[i] = Reg(SHADER_CONSTANT_FETCH + slot * 6 + i);
                if ((f[0] & 3) == 2)
                    LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} tex {} 0x{:08X} {}x{} fmt {} dim {} mipmin {} mipmax {} mipaddr 0x{:08X} packed {} lodbias {} filter 0x{:X} expadj {} raw {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} device sampler {:08X} {:08X}",
                        g_frameIndex, g_draws.load(), slot, f[1] & 0x1FFFF000, (f[2] & 0x1FFF) + 1, ((f[2] >> 13) & 0x1FFF) + 1, f[1] & 0x3F,
                        (f[5] >> 9) & 3, (f[4] >> 2) & 0xF, (f[4] >> 6) & 0xF, f[5] & 0x1FFFF000, (f[5] >> 11) & 1,
                        int32_t(f[4] << 10) >> 22, (f[3] >> 19) & 0x3F, int32_t(f[3] << 13) >> 26, f[0], f[1], f[2], f[3], f[4], f[5],
                        slot < 16 ? uint32_t(g_device->samplerStates[slot].data[0].get()) : 0u, slot < 16 ? uint32_t(g_device->samplerStates[slot].data[3].get()) : 0u);
            }
            GuestTexture* texture = GetTexture(slot);
            if (TraceFrame() && (Reg(SHADER_CONSTANT_FETCH + slot * 6) & 3) == 2)
                LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} bind slot {} texture {} descriptor {} view {} {}", g_frameIndex, g_draws.load(), slot,
                    static_cast<const void*>(texture), texture != nullptr ? int64_t(texture->descriptorIndex) : -1,
                    texture != nullptr ? int(texture->viewDimension) : -1, texture != s_bound[slot] ? "set" : "cached");
            if (texture != s_bound[slot])
            {
                SetTexture(g_device, slot, texture);
                s_bound[slot] = texture;
            }
        }
    }

    // Texture cache eviction (command processor thread, at the end of a frame). Every texture the
    // game ever fetched stayed cached, each with a descriptor of the 32768-entry texture table:
    // after ~20 minutes in new areas the table overflowed and the next descriptor write crashed
    // in the driver. Textures unused for a while are destroyed through DestructResource (after the
    // GPU is done with the frames that used them); the bindings are reset every frame, so an
    // evicted texture is not bound anywhere. RELIBERTY_XENOS_NO_TEXTURE_EVICTION: old behaviour.
    static void EvictUnusedTextures()
    {
        static const bool s_noEviction = Debug::Get("XENOS_NO_TEXTURE_EVICTION") != nullptr;
        if (s_noEviction || (g_frameIndex % 60) != 0)
            return;
        // ~30 s at 60 fps; when the cache is large, everything not seen for ~5 s.
        const uint32_t maxAge = g_textureCache.size() > 20000 ? 300u : 1800u;
        uint32_t evicted = 0;
        for (auto it = g_textureCache.begin(); it != g_textureCache.end();)
        {
            if (it->second.texture != nullptr && g_frameIndex - it->second.lastUsedFrame > maxAge)
            {
                DestructResource(it->second.texture);
                it = g_textureCache.erase(it);
                ++evicted;
            }
            else
            {
                ++it;
            }
        }
        g_texturesEvicted += evicted;
    }

    // ---------------------------------------------------------------------------------------
    // Render thread side.
    // ---------------------------------------------------------------------------------------
    struct DrawStream
    {
        const void* data;      // big endian copy uploaded per draw, or null when cached
        RenderBuffer* buffer;  // cached GPU vertex buffer (see GetCachedVertexBuffer)
        uint32_t size;
        uint32_t stride;
    };

    // ---------------------------------------------------------------------------------------
    // Vertex buffer cache. Streams of 16 KB and up are checked once a frame (sparse sample, full
    // hash every 8th) and kept in a GPU buffer. Smaller streams are the props draw distance adds,
    // but also the streaming windows that are used once: caching every one of those grew the map
    // to millions of entries. A small stream is only promoted after the same bytes are seen on a
    // later frame, and the map stops admitting new keys at kVertexCacheCap.
    // ---------------------------------------------------------------------------------------
    static constexpr uint32_t kCachedStreamMinSize = 0x40;
    static constexpr uint32_t kVertexCacheCap = 32768;

    // Packed 2_10_10_10 attributes (normals, tangents) rewritten in a big endian stream copy as
    // signed bytes (same size and position, so strides and offsets stay valid).
    static void ConvertDec3N(uint8_t* data, uint32_t size, uint32_t stride, const uint32_t* offsets, uint32_t offsetCount)
    {
        static const bool s_byte4n = Debug::Get("XENOS_DEC3N_BYTE4N") != nullptr;
        if (stride == 0 || !s_byte4n)
            return; // fetched natively as R10G10B10A2_SNORM (see video.cpp)
        for (uint32_t k = 0; k < offsetCount; k++)
        {
            for (size_t offset = offsets[k]; offset + 4 <= size; offset += stride)
            {
                uint32_t packed;
                memcpy(&packed, data + offset, 4);
                packed = ByteSwap(packed); // guest big endian: x in bits 0-9, y 10-19, z 20-29, w 30-31
                auto component = [&](uint32_t shift) {
                    const int32_t v = int32_t(packed << (22 - shift)) >> 22; // signed 10 bits
                    return int8_t(std::clamp(v / 4, -127, 127));
                };
                const int8_t w = int8_t(int32_t(packed) >> 30) * 127;
                // Stored so that the upload's 32-bit byte swap leaves x,y,z,w in byte order.
                const uint8_t bytes[4] = { uint8_t(w), uint8_t(component(20)), uint8_t(component(10)), uint8_t(component(0)) };
                memcpy(data + offset, bytes, 4);
            }
        }
    }

    struct CachedVertexBuffer
    {
        std::unique_ptr<RenderBuffer> buffer;
        uint64_t contentHash = 0;
        uint64_t sparseHash = 0;
        uint32_t checkedFrame = ~0u;
        uint32_t lastUsedFrame = 0;
        bool hashed = false; // contentHash is valid; a GPU buffer exists only after the bytes repeat
    };
    static std::unordered_map<uint64_t, CachedVertexBuffer> g_vertexBufferCache;
    static std::atomic<uint64_t> g_vertexBufferUploadBytes{ 0 };
    static std::atomic<uint64_t> g_vertexBufferUploads{ 0 }, g_vertexBufferChecks{ 0 }, g_vertexBufferCheckBytes{ 0 };

    struct UploadBufferArgs
    {
        RenderBuffer* buffer;
        const void* data;
        uint32_t size;
        bool native = false; // data is already host endian (index buffers); else 32-bit big endian words
    };

    // Debug: global memory barrier after every vertex/index buffer upload (while
    // <debug dir>/upload_barrier exists).
    static bool g_uploadBarrier = false;
    // Debug: global memory barrier after internal passes, bit mask read live from
    // <debug dir>/pass_barrier (1 texture upload, 2 resolve, 4 clear, 8 color->depth,
    // 16 depth->color, 32 depth restore, 64 copy region).
    static std::atomic<uint32_t> g_passBarrierMask{ 0 };
    static std::atomic<bool> g_barrierSplitOnly{ false };
    static std::atomic<bool> g_barrierRebind{ false };
    static void PassBarrier(uint32_t bit)
    {
        if (g_passBarrierMask.load(std::memory_order_relaxed) & bit)
            g_commandLists[g_frame]->globalMemoryBarrier();
    }

    static void ProcUploadBuffer(const RenderCommand& cmd)
    {
        const auto& args = *reinterpret_cast<const UploadBufferArgs*>(cmd.xenos.args);
        auto& commandList = g_commandLists[g_frame];
        auto allocation = args.native ? g_uploadAllocators[g_frame].allocate<false>(args.data, args.size, 0x4)
            : g_uploadAllocators[g_frame].allocate<true>(reinterpret_cast<const uint32_t*>(args.data), args.size, 0x4);
        commandList->barriers(RenderBarrierStage::COPY, RenderBufferBarrier(args.buffer, RenderBufferAccess::WRITE));
        commandList->copyBufferRegion(args.buffer->at(0), allocation.buffer->at(allocation.offset), args.size);
        commandList->barriers(RenderBarrierStage::GRAPHICS, RenderBufferBarrier(args.buffer, RenderBufferAccess::READ));
        if (g_uploadBarrier)
            commandList->globalMemoryBarrier();
    }

    static void ProcReleaseBuffer(const RenderCommand& cmd)
    {
        // Destroyed once this frame's command list has finished on the GPU.
        g_tempBuffers[g_frame].emplace_back(reinterpret_cast<RenderBuffer*>(const_cast<void*>(cmd.xenos.args)));
    }

    static void ReleaseCachedBuffer(std::unique_ptr<RenderBuffer>& buffer)
    {
        if (buffer == nullptr)
            return;
        RenderCommand cmd;
        cmd.type = RenderCommandType::XenosReleaseBuffer;
        cmd.xenos.args = buffer.release();
        g_renderQueue.enqueue(cmd);
    }

    // Fixed table of streams that were copied this frame. A later frame with the same bytes promotes
    // the stream into the GPU cache. One-shot streaming windows never enter the map.
    struct StreamSight
    {
        uint64_t key = 0;
        uint64_t hash = 0;
        uint32_t frame = ~0u;
    };
    static StreamSight g_streamSight[1u << 16];

    static bool RepeatedStream(uint64_t key, uint64_t hash)
    {
        StreamSight& slot = g_streamSight[uint32_t(key) & ((1u << 16) - 1)];
        const bool repeat = slot.frame != ~0u && slot.key == key && slot.hash == hash
            && slot.frame != g_frameIndex && g_frameIndex - slot.frame < 8;
        slot.key = key;
        slot.hash = hash;
        slot.frame = g_frameIndex;
        return repeat;
    }

    // Null when the map is at kVertexCacheCap and this key is new: the caller copies the draw.
    static CachedVertexBuffer* FindOrAdmit(uint64_t key)
    {
        auto it = g_vertexBufferCache.find(key);
        if (it == g_vertexBufferCache.end())
        {
            if (g_vertexBufferCache.size() >= kVertexCacheCap)
                return nullptr;
            it = g_vertexBufferCache.emplace(key, CachedVertexBuffer{}).first;
        }
        it->second.lastUsedFrame = g_frameIndex;
        return &it->second;
    }

    static RenderBuffer* GetCachedVertexBuffer(uint32_t address, uint32_t size, uint32_t stride, const uint32_t* dec3nOffsets, uint32_t dec3nCount)
    {
        uint32_t keyWords[4 + 16] = { address, size, stride, dec3nCount };
        for (uint32_t k = 0; k < dec3nCount && k < 16; k++)
            keyWords[4 + k] = dec3nOffsets[k];
        const uint64_t key = XXH3_64bits(keyWords, (4 + std::min<uint32_t>(dec3nCount, 16)) * sizeof(uint32_t));
        const uint8_t* source = g_memory.base + GpuCP::GpuToGuest(address);
        // Below the sparse window the whole stream is hashed. It joins the map only when that hash
        // repeats on a later frame, so a streaming window used once never becomes an entry.
        constexpr size_t kSampleSize = 64, kSamples = 64;
        const bool fitsInSample = size < kSampleSize * kSamples;
        CachedVertexBuffer* admitted = nullptr;
        if (fitsInSample)
        {
            auto it = g_vertexBufferCache.find(key);
            if (it == g_vertexBufferCache.end())
            {
                const uint64_t hash = XXH3_64bits(source, size);
                ++g_vertexBufferChecks;
                g_vertexBufferCheckBytes += size;
                if (!RepeatedStream(key, hash))
                    return nullptr;
                admitted = FindOrAdmit(key);
                if (admitted == nullptr)
                    return nullptr;
                admitted->hashed = true;
                admitted->contentHash = hash;
                admitted->checkedFrame = g_frameIndex;
            }
            else
            {
                admitted = &it->second;
                admitted->lastUsedFrame = g_frameIndex;
                if (admitted->checkedFrame == g_frameIndex)
                    return admitted->buffer.get();
                const uint64_t hash = XXH3_64bits(source, size);
                ++g_vertexBufferChecks;
                g_vertexBufferCheckBytes += size;
                admitted->checkedFrame = g_frameIndex;
                if (admitted->buffer != nullptr && admitted->contentHash == hash)
                    return admitted->buffer.get();
                if (admitted->buffer != nullptr)
                    ReleaseCachedBuffer(admitted->buffer);
                if (!admitted->hashed || admitted->contentHash != hash)
                {
                    admitted->hashed = true;
                    admitted->contentHash = hash;
                    return nullptr;
                }
            }
        }
        else
        {
            admitted = FindOrAdmit(key);
            if (admitted == nullptr)
                return nullptr;
            if (admitted->buffer != nullptr && admitted->checkedFrame == g_frameIndex)
                return admitted->buffer.get();
            CachedVertexBuffer& entry = *admitted;
            entry.checkedFrame = g_frameIndex;
            // Like textures: a sparse check every frame (catches streaming reusing the memory) and the
            // full hash every 8th frame, staggered (in-place edits such as vehicle damage show up within
            // 8 frames). Full hashing of every cached buffer was ~18 MB per frame outdoors.
            static const bool s_fullBufferHash = Debug::Get("XENOS_FULL_BUFFER_HASH") != nullptr;
            uint8_t samples[kSampleSize * kSamples];
            const size_t step = (size - kSampleSize) / (kSamples - 1);
            for (size_t i = 0; i < kSamples; i++)
                memcpy(samples + i * kSampleSize, source + i * step, kSampleSize);
            const uint64_t sparse = XXH3_64bits(samples, sizeof(samples));
            if (entry.buffer != nullptr && !s_fullBufferHash && sparse == entry.sparseHash &&
                ((g_frameIndex + (address >> 12)) % 8) != 0)
                return entry.buffer.get();
            entry.sparseHash = sparse;
            const uint64_t hash = XXH3_64bits(source, size);
            ++g_vertexBufferChecks;
            g_vertexBufferCheckBytes += size;
            if (entry.buffer != nullptr && entry.contentHash == hash)
                return entry.buffer.get();
            entry.contentHash = hash;
            entry.hashed = true;
        }

        if (admitted->buffer == nullptr)
            admitted->buffer = ::g_device->createBuffer(RenderBufferDesc::VertexBuffer(size, GetBufferHeapType(), RenderBufferFlag::INDEX));
        auto* data = reinterpret_cast<uint8_t*>(g_intermediaryUploadAllocator.allocate(source, size));
        ConvertDec3N(data, size, stride, dec3nOffsets, dec3nCount);
        g_vertexBufferUploadBytes += size;
        ++g_vertexBufferUploads;

        UploadBufferArgs args{ admitted->buffer.get(), data, size };
        RenderCommand cmd;
        cmd.type = RenderCommandType::XenosUploadBuffer;
        cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
        g_renderQueue.enqueue(cmd);
        return admitted->buffer.get();
    }

    // Index data in its own cached GPU buffer (same cache and checks as vertex buffers), converted
    // to host endian. Copying and swapping all indices of every draw on both threads was the CP
    // thread's largest remaining cost outdoors.
    static void CopyIndices(void* destination, const uint8_t* source, uint32_t count, uint32_t endian, bool index32)
    {
        if (index32)
        {
            auto* out = reinterpret_cast<uint32_t*>(destination);
            const auto* in = reinterpret_cast<const uint32_t*>(source);
            if (endian == 2)
                for (uint32_t i = 0; i < count; i++) out[i] = __builtin_bswap32(in[i]);
            else if (endian == 3)
                for (uint32_t i = 0; i < count; i++) out[i] = (in[i] >> 16) | (in[i] << 16);
            else
                memcpy(out, in, size_t(count) * 4);
        }
        else
        {
            auto* out = reinterpret_cast<uint16_t*>(destination);
            const auto* in = reinterpret_cast<const uint16_t*>(source);
            if (endian == 1)
                for (uint32_t i = 0; i < count; i++) out[i] = __builtin_bswap16(in[i]);
            else
                memcpy(out, in, size_t(count) * 2);
        }
    }

    static constexpr uint32_t kCachedIndexMinSize = 0x20;
    static std::atomic<uint64_t> g_indexBufferUploads{ 0 };

    static RenderBuffer* GetCachedIndexBuffer(uint32_t address, uint32_t count, uint32_t endian, bool index32)
    {
        const uint32_t size = count * (index32 ? 4 : 2);
        const uint32_t keyWords[5] = { address, size, endian, index32 ? 1u : 0u, 0x1DE8B0F5u };
        const uint64_t key = XXH3_64bits(keyWords, sizeof(keyWords));
        const uint8_t* source = g_memory.base + GpuCP::GpuToGuest(address);
        constexpr size_t kSampleSize = 64, kSamples = 32;
        const bool fitsInSample = size < kSampleSize * kSamples;
        CachedVertexBuffer* admitted = nullptr;
        if (fitsInSample)
        {
            auto it = g_vertexBufferCache.find(key);
            if (it == g_vertexBufferCache.end())
            {
                const uint64_t hash = XXH3_64bits(source, size);
                if (!RepeatedStream(key, hash))
                    return nullptr;
                admitted = FindOrAdmit(key);
                if (admitted == nullptr)
                    return nullptr;
                admitted->hashed = true;
                admitted->contentHash = hash;
                admitted->checkedFrame = g_frameIndex;
            }
            else
            {
                admitted = &it->second;
                admitted->lastUsedFrame = g_frameIndex;
                if (admitted->checkedFrame == g_frameIndex)
                    return admitted->buffer.get();
                const uint64_t hash = XXH3_64bits(source, size);
                admitted->checkedFrame = g_frameIndex;
                if (admitted->buffer != nullptr && admitted->contentHash == hash)
                    return admitted->buffer.get();
                if (admitted->buffer != nullptr)
                    ReleaseCachedBuffer(admitted->buffer);
                if (!admitted->hashed || admitted->contentHash != hash)
                {
                    admitted->hashed = true;
                    admitted->contentHash = hash;
                    return nullptr;
                }
            }
        }
        else
        {
            admitted = FindOrAdmit(key);
            if (admitted == nullptr)
                return nullptr;
            if (admitted->buffer != nullptr && admitted->checkedFrame == g_frameIndex)
                return admitted->buffer.get();
            CachedVertexBuffer& entry = *admitted;
            entry.checkedFrame = g_frameIndex;
            static const bool s_fullBufferHash = Debug::Get("XENOS_FULL_BUFFER_HASH") != nullptr;
            uint8_t samples[kSampleSize * kSamples];
            const size_t step = (size - kSampleSize) / (kSamples - 1);
            for (size_t i = 0; i < kSamples; i++)
                memcpy(samples + i * kSampleSize, source + i * step, kSampleSize);
            const uint64_t sparse = XXH3_64bits(samples, sizeof(samples));
            if (entry.buffer != nullptr && !s_fullBufferHash && sparse == entry.sparseHash &&
                ((g_frameIndex + (address >> 12)) % 8) != 0)
                return entry.buffer.get();
            entry.sparseHash = sparse;
            const uint64_t hash = XXH3_64bits(source, size);
            if (entry.buffer != nullptr && entry.contentHash == hash)
                return entry.buffer.get();
            entry.contentHash = hash;
            entry.hashed = true;
        }

        if (admitted->buffer == nullptr)
            admitted->buffer = ::g_device->createBuffer(RenderBufferDesc::VertexBuffer(size, GetBufferHeapType(), RenderBufferFlag::INDEX));
        void* data = g_intermediaryUploadAllocator.allocate(size);
        CopyIndices(data, source, count, endian, index32);
        ++g_indexBufferUploads;

        UploadBufferArgs args{ admitted->buffer.get(), data, size, true };
        RenderCommand cmd;
        cmd.type = RenderCommandType::XenosUploadBuffer;
        cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
        g_renderQueue.enqueue(cmd);
        return admitted->buffer.get();
    }

    // Called at each swap. Entries that never earned a GPU buffer (a streaming window seen once)
    // go after a few frames, and only a few real buffers are destroyed per present. Walking the
    // map from a cursor keeps a cold entry reachable instead of always restarting at the front.
    static void TrimVertexBufferCache()
    {
        if (g_vertexBufferCache.empty())
            return;
        static uint64_t s_key = 0;
        static bool s_have = false;
        auto it = s_have ? g_vertexBufferCache.find(s_key) : g_vertexBufferCache.end();
        if (it == g_vertexBufferCache.end())
            it = g_vertexBufferCache.begin();
        uint32_t scanned = 0, droppedBuffers = 0, droppedEmpty = 0;
        const uint32_t limit = uint32_t(g_vertexBufferCache.size());
        while (scanned < 4096 && scanned < limit && droppedBuffers < 64 && droppedEmpty < 2048)
        {
            auto cur = it;
            ++it;
            const bool atEnd = it == g_vertexBufferCache.end();
            const uint32_t age = g_frameIndex - cur->second.lastUsedFrame;
            const bool drop = cur->second.buffer != nullptr ? age > 120 : age > 8;
            if (drop)
            {
                if (cur->second.buffer != nullptr)
                {
                    ReleaseCachedBuffer(cur->second.buffer);
                    ++droppedBuffers;
                }
                else
                {
                    ++droppedEmpty;
                }
                g_vertexBufferCache.erase(cur);
            }
            ++scanned;
            if (g_vertexBufferCache.empty())
                break;
            if (atEnd)
                it = g_vertexBufferCache.begin();
        }
        if (g_vertexBufferCache.empty())
        {
            s_have = false;
            return;
        }
        if (it == g_vertexBufferCache.end())
            it = g_vertexBufferCache.begin();
        s_key = it->first;
        s_have = true;
    }

    // Half-pixel offset of the sun shadow map geometry: 0 host, 1 guest (default), 2 mirror (dev:
    // <debug dir>/shadow_half_pixel).
    static std::atomic<int> g_shadowHalfPixelMode{ 1 };

    struct DrawArgs
    {
        uint32_t primitiveType;
        uint32_t vertexCount; // or index count
        int32_t baseVertex;   // VGT_INDX_OFFSET
        const void* indexData; // native endian, already swapped
        RenderBuffer* indexBuffer; // cached index buffer (instead of indexData)
        uint32_t indexSize; // 2 or 4, 0 = not indexed
        uint32_t streamCount;
        DrawStream streams[16];

        // Pipeline and fixed function state.
        bool zEnable, zWriteEnable, stencilEnable, stencilTwoSided, alphaBlendEnable;
        RenderComparisonFunction zFunc, stencilFunc, stencilFuncCCW;
        int32_t depthBias; float slopeScaledDepthBias; // host units; only the overlay_bias dev knob sets them
        RenderStencilOp stencilFail, stencilZFail, stencilPass, stencilFailCCW, stencilZFailCCW, stencilPassCCW;
        uint32_t stencilRef, stencilMask, stencilWriteMask;          // host front faces
        uint32_t stencilRefBack, stencilMaskBack, stencilWriteMaskBack; // host back faces
        RenderBlend srcBlend, destBlend, srcBlendAlpha, destBlendAlpha;
        RenderBlendOperation blendOp, blendOpAlpha;
        RenderCullMode cullMode;
        RenderFrontFace frontFace;
        bool depthClamp;
        bool clipPlaneEnabled; // user clip plane 0 (PA_CL_CLIP_CNTL UCP_ENA_0)
        float clipPlane[4];    // in clip space, dot(position, plane) < 0 is clipped
        uint32_t colorWriteEnable;
        bool alphaTest;      // RB_COLORCONTROL alpha test or alpha-to-mask (emulated as a test)
        float alphaRef;
        uint32_t unsignedFloatTargets; // bit i: RT i is k_2_10_10_10_FLOAT (see SPEC_CONSTANT_UNSIGNED_FLOAT_RT0)
        uint32_t unsignedFloatBlendTargets; // same, with blending on: alpha-only clamp (SPEC_CONSTANT_UNSIGNED_FLOAT_BLEND_RT0)
        float colorExpBias[4]; // RB_COLOR_INFO exponent bias of each render target, as 2^bias
        RenderViewport viewport;
        RenderRect scissor;
        GuestSurface* extraTargets[3];
        uint8_t extraWriteMasks[3];
        uint32_t extraBlend[3]; // raw RB_BLENDCONTROL1..3, 0 = like RT0
        float halfPixelX, halfPixelY; // D3D9 half-pixel offset in NDC (0: none)
        bool halfPixelFromFramebuffer; // old behaviour: from the framebuffer size
        bool guestHalfPixel; // geometry offset by half a guest pixel, not half a host pixel (sun shadow map geometry)
        bool interpolantShift; // the pixel shader samples a resolve: shift its interpolants (g_InterpolantShift)
        bool barrierBefore; // debug: global memory barrier before the draw (<debug dir>/barrier_shader)
        const char* profileVs; const char* profilePs; // shader names for RELIBERTY_GPU_PROFILE_DRAWS
        bool foliagePrepass; // alpha-tested foliage: depth first, then colour with early depth (g_foliagePrepass)
        uint32_t hostTexelOffsetSlots; // bit i: fetch constant i's texel offsets are host texels in this draw (g_FetchScale 1)
        bool shadowFilter; float shadowBias; // sun shadow compares (g_ShadowFilter, g_ShadowBias)
        float shadowRotation; // turns their kernel (g_ShadowRotation), see ShadowRotation
        float rasterScale; // 0: the scene's resolution scale. The sun shadow pass uses the map's own scale.
    };

    static RenderComparisonFunction ConvertCompare(uint32_t value)
    {
        static constexpr RenderComparisonFunction table[] =
        {
            RenderComparisonFunction::NEVER, RenderComparisonFunction::LESS, RenderComparisonFunction::EQUAL,
            RenderComparisonFunction::LESS_EQUAL, RenderComparisonFunction::GREATER, RenderComparisonFunction::NOT_EQUAL,
            RenderComparisonFunction::GREATER_EQUAL, RenderComparisonFunction::ALWAYS,
        };
        return table[value & 7];
    }

    static RenderStencilOp ConvertStencil(uint32_t value)
    {
        static constexpr RenderStencilOp table[] =
        {
            RenderStencilOp::KEEP, RenderStencilOp::ZERO, RenderStencilOp::REPLACE, RenderStencilOp::INCREMENT_AND_CLAMP,
            RenderStencilOp::DECREMENT_AND_CLAMP, RenderStencilOp::INVERT, RenderStencilOp::INCREMENT_AND_WRAP,
            RenderStencilOp::DECREMENT_AND_WRAP,
        };
        return table[value & 7];
    }

    static RenderBlend ConvertBlend(uint32_t value)
    {
        switch (value)
        {
        case 0: return RenderBlend::ZERO;
        case 1: return RenderBlend::ONE;
        case 4: return RenderBlend::SRC_COLOR;
        case 5: return RenderBlend::INV_SRC_COLOR;
        case 6: return RenderBlend::SRC_ALPHA;
        case 7: return RenderBlend::INV_SRC_ALPHA;
        case 8: return RenderBlend::DEST_COLOR;
        case 9: return RenderBlend::INV_DEST_COLOR;
        case 10: return RenderBlend::DEST_ALPHA;
        case 11: return RenderBlend::INV_DEST_ALPHA;
        case 12: case 14: return RenderBlend::BLEND_FACTOR;
        case 13: case 15: return RenderBlend::INV_BLEND_FACTOR;
        case 16: return RenderBlend::SRC_ALPHA_SAT;
        default: return RenderBlend::ONE;
        }
    }

    static RenderBlendOperation ConvertBlendOp(uint32_t value)
    {
        switch (value)
        {
        case 1: return RenderBlendOperation::SUBTRACT;
        case 2: return RenderBlendOperation::MIN;
        case 3: return RenderBlendOperation::MAX;
        case 4: return RenderBlendOperation::REV_SUBTRACT;
        default: return RenderBlendOperation::ADD;
        }
    }

    // Xenos RB_BLENDCONTROLn: bits 0-4 src, 5-7 op, 8-12 dst, 16-20 src alpha, 21-23 op alpha, 24-28 dst alpha.
    static void DecodeBlendControl(uint32_t blend, RenderBlendDesc& desc)
    {
        desc.blendEnabled = (blend & 0x1FFF1FFF) != 0x00010001;
        desc.srcBlend = desc.blendEnabled ? ConvertBlend(blend & 0x1F) : RenderBlend::ONE;
        desc.blendOp = desc.blendEnabled ? ConvertBlendOp((blend >> 5) & 7) : RenderBlendOperation::ADD;
        desc.dstBlend = desc.blendEnabled ? ConvertBlend((blend >> 8) & 0x1F) : RenderBlend::ZERO;
        desc.srcBlendAlpha = desc.blendEnabled ? ConvertBlend((blend >> 16) & 0x1F) : RenderBlend::ONE;
        desc.blendOpAlpha = desc.blendEnabled ? ConvertBlendOp((blend >> 21) & 7) : RenderBlendOperation::ADD;
        desc.dstBlendAlpha = desc.blendEnabled ? ConvertBlend((blend >> 24) & 0x1F) : RenderBlend::ZERO;
    }

    // ---------------------------------------------------------------------------------------
    // Frame dumps (dev builds): `<debug dir>/framedump.request` with one request per line arms the
    // next frame, and everything is read back from that one frame (a moving scene can't be compared
    // across frames). `framedump.busy` exists until the files are written:
    //   <hex address>[1]   a resolve texture at the end of the frame (1: depth-as-color copy)
    //   after <name>       the render target right after the first draw whose pixel or vertex
    //                      shader file name contains <name> (a pass's output before later passes add to it)
    //   mips <hex address> every level of the mip chain assembled from resolves at that base
    //                      (GetMippedResolve), as shaders sample it
    //   light <x> <y> <z>  the render target just before and after the lighting pass of the deferred
    //                      light at that position (VS c209): light_before / light_after
    // Each item is written to <debug dir>/framedump/<label>.raw (host texels, rows packed) with
    // <label>.txt: "<width> <height> <format name> <bytes per texel> frame <n>".
    // ---------------------------------------------------------------------------------------
    struct FrameDumpItem
    {
        std::string label;
        std::unique_ptr<RenderBuffer> buffer;
        uint32_t width = 0, height = 0;
        RenderFormat format = RenderFormat::UNKNOWN;
    };
    static std::vector<std::string> g_frameDumpRequests; // armed for the frame being recorded
    static std::vector<std::string> g_frameDumpAfterPending; // "after" names not seen yet this frame
    static std::vector<FrameDumpItem> g_frameDumpItems;
    static uint32_t g_frameDumpCountdown = 0;
    static uint32_t g_frameDumpFrame = 0;
    static bool g_frameDumpLightPending = false; // "light x y z": the light volume to dump around
    static float g_frameDumpLight[3]{};

    // "light x y z": the deferred light whose VS c209 (gDeferredLightPosition) is within 5 cm, at its
    // colour (lighting) pass. True when this draw is it.
    static bool FrameDumpIsLight(uint32_t colorWriteEnable)
    {
        if (!g_frameDumpLightPending || colorWriteEnable == 0 || g_renderTarget == nullptr)
            return false;
        for (uint32_t i = 0; i < 3; i++)
        {
            const float v = std::bit_cast<float>(ByteSwap(g_vertexShaderConstants[209 * 4 + i]));
            if (std::fabs(v - g_frameDumpLight[i]) > 0.05f)
                return false;
        }
        return true;
    }

    static const char* FrameDumpFormatName(RenderFormat format)
    {
        switch (format)
        {
        case RenderFormat::R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
        case RenderFormat::B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
        case RenderFormat::R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
        case RenderFormat::R16G16_FLOAT: return "R16G16_FLOAT";
        case RenderFormat::R32_FLOAT: return "R32_FLOAT";
        default: return "OTHER";
        }
    }

    static void FrameDumpCopy(std::string label, GuestBaseTexture* texture, uint32_t width, uint32_t height, uint32_t level = 0)
    {
        if (texture == nullptr || texture->texture == nullptr || RenderFormatIsDepth(texture->format))
        {
            LOGF_IMPL(Utility, "Xenos", "framedump {}: nothing to read back", label);
            return;
        }
        FrameDumpItem item;
        item.label = std::move(label);
        item.width = width;
        item.height = height;
        item.format = texture->format;
        item.buffer = ::g_device->createBuffer(RenderBufferDesc::ReadbackBuffer(uint64_t(width) * height * RenderFormatSize(texture->format)));
        const RenderTextureLayout previous = texture->layout;
        AddBarrier(texture, RenderTextureLayout::COPY_SOURCE);
        FlushBarriers();
        g_commandLists[g_frame]->copyTextureRegion(
            RenderTextureCopyLocation::PlacedFootprint(item.buffer.get(), texture->format, width, height, 1, width, 0),
            RenderTextureCopyLocation::Subresource(texture->texture, level));
        // Back to the layout it was used in (a texture not written again is sampled as it is).
        if (previous != RenderTextureLayout::UNKNOWN && previous != RenderTextureLayout::COPY_SOURCE)
        {
            AddBarrier(texture, previous);
            FlushBarriers();
        }
        g_frameDumpItems.push_back(std::move(item));
    }

    // After a draw (render thread): "after <name>" requests of the armed frame.
    static void FrameDumpAfterDraw()
    {
        if (g_frameDumpAfterPending.empty() || g_renderTarget == nullptr)
            return;
        auto* ps = g_pipelineState.pixelShader;
        auto* vs = g_pipelineState.vertexShader;
        const char* name = ps != nullptr && ps->shaderCacheEntry != nullptr ? ps->shaderCacheEntry->filename : nullptr;
        const char* vsName = vs != nullptr && vs->shaderCacheEntry != nullptr ? vs->shaderCacheEntry->filename : nullptr;
        if (name == nullptr && vsName == nullptr)
            return;
        for (auto it = g_frameDumpAfterPending.begin(); it != g_frameDumpAfterPending.end();)
        {
            // The pixel or the vertex shader name (several passes share a pixel shader).
            if ((name == nullptr || strstr(name, it->c_str()) == nullptr) && (vsName == nullptr || strstr(vsName, it->c_str()) == nullptr))
            {
                ++it;
                continue;
            }
            std::string label = "after_" + *it;
            for (char& c : label)
                if (c == '/' || c == '.' || c == ' ')
                    c = '_';
            FrameDumpCopy(label, g_renderTarget, ScaledSize(g_renderTarget->width, g_renderTarget->scale), ScaledSize(g_renderTarget->height, g_renderTarget->scale));
            // The copy ended the render pass and moved the target out of COLOR_WRITE.
            AddBarrier(g_renderTarget, RenderTextureLayout::COLOR_WRITE);
            FlushBarriers();
            g_dirtyStates.renderTargetAndDepthStencil = true;
            LOGF_IMPL(Utility, "Xenos", "framedump: {} after draw of {} | {}", label, vsName ? vsName : "?", name ? name : "?");
            it = g_frameDumpAfterPending.erase(it);
        }
    }

    static void ProcDraw(const RenderCommand& cmd)
    {
        const auto& args = *reinterpret_cast<const DrawArgs*>(cmd.xenos.args);
        // Nothing to render into (no color writes, depth and stencil off): skip.
        if (args.colorWriteEnable == 0 && args.extraTargets[0] == nullptr && !args.zEnable && !args.stencilEnable)
            return;
        MaybeSplitSubmit();
        const bool dumpLight = FrameDumpIsLight(args.colorWriteEnable);
        if (dumpLight)
        {
            // Before the state flush, so the copy doesn't break this draw's render pass setup.
            FrameDumpCopy("light_before", g_renderTarget, ScaledSize(g_renderTarget->width, g_renderTarget->scale), ScaledSize(g_renderTarget->height, g_renderTarget->scale));
            g_dirtyStates.renderTargetAndDepthStencil = true;
        }
        if (args.barrierBefore)
        {
            // <debug dir>/barrier_split exists: only end the render pass (no memory barrier).
            if (g_barrierRebind)
            {
                // Rebinding the descriptor sets makes Turnip invalidate its bindless descriptor cache.
                auto& commandList = g_commandLists[g_frame];
                commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
                commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 1);
                commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 2);
                commandList->setGraphicsDescriptorSet(g_samplerDescriptorSet.get(), 3);
            }
            else if (g_barrierSplitOnly)
                g_commandLists[g_frame]->splitRenderPass();
            else
                g_commandLists[g_frame]->globalMemoryBarrier(); // the render pass restarts at the next draw
        }
        auto& ps = g_pipelineState;
        bool& dirty = g_dirtyStates.pipelineState;

        SetDirtyValue(dirty, ps.zEnable, args.zEnable);
        SetDirtyValue(dirty, ps.zWriteEnable, args.zWriteEnable);
        SetDirtyValue(dirty, ps.zFunc, args.zFunc);
        SetDirtyValue(dirty, ps.stencilEnable, args.stencilEnable);
        SetDirtyValue(dirty, ps.stencilTwoSided, args.stencilTwoSided);
        SetDirtyValue(dirty, ps.stencilFunc, args.stencilFunc);
        SetDirtyValue(dirty, ps.stencilFail, args.stencilFail);
        SetDirtyValue(dirty, ps.stencilZFail, args.stencilZFail);
        SetDirtyValue(dirty, ps.stencilPass, args.stencilPass);
        SetDirtyValue(dirty, ps.stencilFuncCCW, args.stencilFuncCCW);
        SetDirtyValue(dirty, ps.stencilFailCCW, args.stencilFailCCW);
        SetDirtyValue(dirty, ps.stencilZFailCCW, args.stencilZFailCCW);
        SetDirtyValue(dirty, ps.stencilPassCCW, args.stencilPassCCW);
        SetDirtyValue(dirty, ps.stencilRef, args.stencilRef);
        SetDirtyValue(dirty, ps.stencilMask, args.stencilMask);
        SetDirtyValue(dirty, ps.stencilWriteMask, args.stencilWriteMask);
        SetDirtyValue(dirty, ps.stencilRefBack, args.stencilRefBack);
        SetDirtyValue(dirty, ps.stencilMaskBack, args.stencilMaskBack);
        SetDirtyValue(dirty, ps.stencilWriteMaskBack, args.stencilWriteMaskBack);
        SetDirtyValue(dirty, ps.alphaBlendEnable, args.alphaBlendEnable);
        SetDirtyValue(dirty, ps.srcBlend, args.srcBlend);
        SetDirtyValue(dirty, ps.destBlend, args.destBlend);
        SetDirtyValue(dirty, ps.blendOp, args.blendOp);
        SetDirtyValue(dirty, ps.srcBlendAlpha, args.srcBlendAlpha);
        SetDirtyValue(dirty, ps.destBlendAlpha, args.destBlendAlpha);
        SetDirtyValue(dirty, ps.blendOpAlpha, args.blendOpAlpha);
        SetDirtyValue(dirty, ps.cullMode, args.cullMode);
        SetDirtyValue(dirty, ps.frontFace, args.frontFace);
        SetDirtyValue(dirty, ps.depthClamp, args.depthClamp);
        if (g_capabilities.dynamicDepthBias)
        {
            SetDirtyValue(g_dirtyStates.depthBias, g_depthBias, args.depthBias);
            SetDirtyValue(g_dirtyStates.depthBias, g_slopeScaledDepthBias, args.slopeScaledDepthBias);
        }
        else
        {
            SetDirtyValue(dirty, ps.depthBias, args.depthBias);
            SetDirtyValue(dirty, ps.slopeScaledDepthBias, args.slopeScaledDepthBias);
        }
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.clipPlaneEnabled, args.clipPlaneEnabled);
        if (args.clipPlaneEnabled)
            for (uint32_t i = 0; i < 4; i++)
                SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.clipPlane[i], args.clipPlane[i]);
        SetDirtyValue(dirty, ps.colorWriteEnable, args.colorWriteEnable);
        {
            constexpr uint32_t kTargetBits = 0xFu * SPEC_CONSTANT_UNSIGNED_FLOAT_RT0 | 0xFu * SPEC_CONSTANT_UNSIGNED_FLOAT_BLEND_RT0;
            constexpr uint32_t kAlphaBits = SPEC_CONSTANT_ALPHA_TEST | SPEC_CONSTANT_ALPHA_TO_COVERAGE;
            SetDirtyValue(dirty, ps.specConstants, (ps.specConstants & ~(kTargetBits | kAlphaBits))
                | (args.unsignedFloatTargets * SPEC_CONSTANT_UNSIGNED_FLOAT_RT0)
                | (args.unsignedFloatBlendTargets * SPEC_CONSTANT_UNSIGNED_FLOAT_BLEND_RT0)
                | (args.alphaTest ? SPEC_CONSTANT_ALPHA_TEST : 0u));
            SetDirtyValue(dirty, ps.enableAlphaToCoverage, false);
            if (args.alphaTest)
                SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.alphaThreshold, args.alphaRef);
        }
        for (uint32_t i = 0; i < 4; i++)
            SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.colorExpBias[i], args.colorExpBias[i]);

        // Guest pixels -> host pixels. The sun shadow pass is rasterised at the map's scale
        // (args.rasterScale); every other pass uses the scene's.
        const float scale = args.rasterScale != 0.0f ? args.rasterScale : ResolutionScale();
        SetDirtyValue(g_dirtyStates.viewport, g_viewport.x, args.viewport.x * scale);
        SetDirtyValue(g_dirtyStates.viewport, g_viewport.y, args.viewport.y * scale);
        SetDirtyValue(g_dirtyStates.viewport, g_viewport.width, args.viewport.width * scale);
        SetDirtyValue(g_dirtyStates.viewport, g_viewport.height, args.viewport.height * scale);
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.pixelPositionScale, 1.0f / scale);
        SetDirtyValue(g_dirtyStates.viewport, g_viewport.minDepth, args.viewport.minDepth);
        SetDirtyValue(g_dirtyStates.viewport, g_viewport.maxDepth, args.viewport.maxDepth);
        SetDirtyValue(g_dirtyStates.scissorRect, g_scissorTestEnable, true);
        const RenderRect scissor = ScaleScissor(args.scissor, scale, args.halfPixelX != 0.0f);
        SetDirtyValue(g_dirtyStates.scissorRect, g_scissorRect.left, scissor.left);
        SetDirtyValue(g_dirtyStates.scissorRect, g_scissorRect.top, scissor.top);
        SetDirtyValue(g_dirtyStates.scissorRect, g_scissorRect.right, scissor.right);
        SetDirtyValue(g_dirtyStates.scissorRect, g_scissorRect.bottom, scissor.bottom);

        for (uint32_t i = 0; i < 3; i++)
        {
            SetDirtyValue(g_dirtyStates.renderTargetAndDepthStencil, g_extraRenderTargets[i], args.extraTargets[i]);
            SetDirtyValue(dirty, ps.extraRenderTargetFormats[i], args.extraTargets[i] != nullptr ? args.extraTargets[i]->format : RenderFormat::UNKNOWN);
            SetDirtyValue(dirty, ps.extraColorWriteEnable[i], args.extraTargets[i] != nullptr ? args.extraWriteMasks[i] : uint8_t(0));
            SetDirtyValue(dirty, ps.extraBlendControl[i], args.extraTargets[i] != nullptr ? args.extraBlend[i] : 0u);
        }

        SetPrimitiveType(args.primitiveType);

        for (uint32_t i = 0; i < args.streamCount; i++)
        {
            const auto& stream = args.streams[i];
            if (stream.buffer != nullptr)
            {
                g_vertexBufferViews[i].buffer = stream.buffer->at(0);
            }
            else
            {
                auto allocation = g_uploadAllocators[g_frame].allocate<true>(reinterpret_cast<const uint32_t*>(stream.data), stream.size, 0x4);
                g_vertexBufferViews[i].buffer = allocation.buffer->at(allocation.offset);
            }
            g_vertexBufferViews[i].size = stream.size;
            g_inputSlots[i].stride = stream.stride;
            SetDirtyValue(dirty, ps.vertexStrides[i], uint8_t(stream.stride));
        }
        g_dirtyStates.vertexStreamFirst = 0;
        g_dirtyStates.vertexStreamLast = std::max<uint32_t>(args.streamCount, 1) - 1;

        uint32_t indexCount = 0;
        if (args.indexSize != 0)
        {
            if (args.indexBuffer != nullptr)
            {
                g_indexBufferView = RenderIndexBufferView(args.indexBuffer->at(0), args.vertexCount * args.indexSize,
                    args.indexSize == 4 ? RenderFormat::R32_UINT : RenderFormat::R16_UINT);
            }
            else
            {
                auto allocation = g_uploadAllocators[g_frame].allocate<false>(args.indexData, args.vertexCount * args.indexSize, args.indexSize);
                g_indexBufferView = RenderIndexBufferView(allocation.buffer->at(allocation.offset), args.vertexCount * args.indexSize,
                    args.indexSize == 4 ? RenderFormat::R32_UINT : RenderFormat::R16_UINT);
            }
            g_dirtyStates.indices = true;
            indexCount = args.vertexCount;
        }
        // PrimitiveIndexData::prepare() takes the vertex count (it derives the quads / fan triangles
        // itself). Passing vertexCount / 4 drew only the first quarter of every quad list: GTA IV's
        // corona pass lost every corona past that point, so lamp glows (and their reflections)
        // switched off whenever the camera moved one past the cut in the game's corona order.
        // RELIBERTY_XENOS_QUAD_QUARTER restores the old count (A/B).
        else if (args.primitiveType == D3DPT_QUADLIST)
        {
            static const bool s_quadQuarter = Debug::Get("XENOS_QUAD_QUARTER") != nullptr;
            indexCount = g_quadIndexData.prepare(s_quadQuarter ? args.vertexCount / 4 : args.vertexCount);
        }
        else if (!g_capabilities.triangleFan && args.primitiveType == D3DPT_TRIANGLEFAN)
        {
            static const bool s_quadQuarter = Debug::Get("XENOS_QUAD_QUARTER") != nullptr;
            indexCount = g_triangleFanIndexData.prepare(s_quadQuarter ? args.vertexCount - 2 : args.vertexCount);
        }

        static uint32_t s_debugDraws = 0;
        static uint32_t s_debugSceneDraws = 0;
        const bool isScene = args.indexSize != 0 && args.vertexCount > 100 && args.colorWriteEnable != 0;
        const bool logThis = g_debug && (s_debugDraws < 4 || (isScene && s_debugSceneDraws++ < 6));
        if (logThis)
        {
            ++s_debugDraws;
            auto* vs = g_pipelineState.vertexShader;
            auto* pss = g_pipelineState.pixelShader;
            LOGF_IMPL(Utility, "Xenos", "ProcDraw: rt={} ({}x{} fmt {}) ds={} vs={} vsEntry={} ps={} psEntry={} decl={} inputs={} colorWrite={} vp={} {} {} {}",
                (void*)g_renderTarget, g_renderTarget ? g_renderTarget->width : 0, g_renderTarget ? g_renderTarget->height : 0,
                g_renderTarget ? int(g_renderTarget->format) : -1, (void*)g_depthStencil, (void*)vs,
                vs ? (void*)vs->shaderCacheEntry : nullptr, (void*)pss, pss ? (void*)pss->shaderCacheEntry : nullptr,
                (void*)g_pipelineState.vertexDeclaration, g_pipelineState.vertexDeclaration ? g_pipelineState.vertexDeclaration->inputElementCount : 0,
                g_pipelineState.colorWriteEnable, g_viewport.x, g_viewport.y, g_viewport.width, g_viewport.height);
        }

        // D3D9 half-pixel offset: half a pixel of the viewport (the EDRAM surface can be much larger
        // than the viewport, e.g. the 1x1 and 5x5 steps of the luminance reduction).
        // At an internal resolution scale it is half a host pixel: half a guest pixel would shift
        // full-viewport passes by whole host pixels and leave the first column and row uncovered
        // (a 1x1 pass, e.g. the measured luminance, would only fill one of its 2x2 host texels).
        // Sun shadow map geometry: half a guest pixel (args.guestHalfPixel). Dev builds can switch
        // the mode live (<debug dir>/shadow_half_pixel: host, guest, or mirror = the guest shift in
        // the opposite direction, for checking the sign).
        float halfPixelX = args.halfPixelX / scale, halfPixelY = args.halfPixelY / scale;
        if (args.guestHalfPixel)
        {
            const int mode = g_shadowHalfPixelMode.load(std::memory_order_relaxed);
            const float k = mode == 0 ? 0.0f : mode == 2 ? -1.0f : 1.0f;
            halfPixelX += k * (args.halfPixelX - args.halfPixelX / scale);
            halfPixelY += k * (args.halfPixelY - args.halfPixelY / scale);
        }
        g_halfPixelOffsetOverride = !args.halfPixelFromFramebuffer;
        g_halfPixelOffsetOverrideX = halfPixelX;
        g_halfPixelOffsetOverrideY = halfPixelY;
        if (g_halfPixelOffsetOverride)
        {
            SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.halfPixelOffsetX, halfPixelX);
            SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.halfPixelOffsetY, halfPixelY);
        }
        // The geometry moves by half a host pixel (above); the image content must move by half a
        // guest pixel, or every pass reading a scaled texture with screen-mapped coordinates is
        // off by (scale - 1) / 2 host pixels and chained passes (the separable blurs, the screen
        // space shadow filtering) drift: a ghost layer around near objects at 4K. Pixel shaders
        // shift their interpolants by the rest (g_InterpolantShift), in draws that sample a resolve
        // (args.interpolantShift).
        {
            const float rest = args.interpolantShift ? -0.5f * (scale - 1.0f) : 0.0f;
            SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.interpolantShift[0], args.halfPixelX != 0.0f ? rest : 0.0f);
            SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.interpolantShift[1], args.halfPixelY != 0.0f ? rest : 0.0f);
        }
        for (uint32_t slot = 0; slot < std::size(g_sharedConstants.fetchScale); slot++)
            if ((args.hostTexelOffsetSlots >> slot) & 1)
                SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.fetchScale[slot], 1.0f);
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.shadowFilter, args.shadowFilter ? 1u : 0u);
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.shadowBias, args.shadowBias);
        SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.shadowRotation, args.shadowRotation);

        FlushRenderStateForRenderThread();

        if (logThis)
        {
            PipelineState state = g_pipelineState;
            SanitizePipelineState(state);
            auto& pipeline = g_pipelines[XXH3_64bits(&state, sizeof(state))];
            std::string vsc;
            for (uint32_t i = 32; i < 48; i++)
                vsc += fmt::format("{}{:.3g}", (i % 4) == 0 ? (i > 32 ? "] [" : "[") : " ", std::bit_cast<float>(ByteSwap(g_vertexShaderConstants[i])));
            LOGF_IMPL(Utility, "Xenos", "ProcDraw: render-thread VS c8-c11 {}]", vsc);
            LOGF_IMPL(Utility, "Xenos", "ProcDraw: pipeline={} framebuffer={} ({}x{}) scissor {} ({},{},{},{}) extras {} {} depth {} zEnable {} stencil {} prim {} count {}",
                (void*)pipeline.get(), (void*)g_framebuffer, g_framebuffer ? g_framebuffer->getWidth() : 0, g_framebuffer ? g_framebuffer->getHeight() : 0,
                g_scissorTestEnable, g_scissorRect.left, g_scissorRect.top, g_scissorRect.right, g_scissorRect.bottom,
                (void*)g_extraRenderTargets[0], (void*)g_extraRenderTargets[1], (void*)g_depthStencil, g_pipelineState.zEnable,
                g_pipelineState.stencilEnable, int(g_pipelineState.primitiveTopology), args.vertexCount);
        }

        const auto issue = [&]()
        {
            if (indexCount != 0)
                g_commandLists[g_frame]->drawIndexedInstanced(indexCount, 1, 0, args.indexSize != 0 ? args.baseVertex : 0, 0);
            else
                g_commandLists[g_frame]->drawInstanced(args.vertexCount, 1, uint32_t(args.baseVertex), 0);
        };
        if (args.foliagePrepass)
        {
            // Depth (and stencil) only: no colour target written, everything else as the game set it.
            auto& ps = g_pipelineState;
            bool& dirty = g_dirtyStates.pipelineState;
            SetDirtyValue(dirty, ps.colorWriteEnable, 0u);
            for (uint32_t i = 0; i < 3; i++)
                SetDirtyValue(dirty, ps.extraColorWriteEnable[i], uint8_t(0));
            FlushRenderStateForRenderThread();
            issue();
            ProfileDraw(args.profileVs, "foliage depth", indexCount != 0 ? indexCount : args.vertexCount);

            // Colour: no depth or stencil writes (early depth test), the comparison widened to
            // equal, biased a few units towards the camera (reversed depth: GREATER is nearer).
            const bool greater = args.zFunc == RenderComparisonFunction::GREATER || args.zFunc == RenderComparisonFunction::GREATER_EQUAL;
            SetDirtyValue(dirty, ps.colorWriteEnable, args.colorWriteEnable);
            for (uint32_t i = 0; i < 3; i++)
                SetDirtyValue(dirty, ps.extraColorWriteEnable[i], args.extraTargets[i] != nullptr ? args.extraWriteMasks[i] : uint8_t(0));
            SetDirtyValue(dirty, ps.zWriteEnable, false);
            SetDirtyValue(dirty, ps.zFunc, greater ? RenderComparisonFunction::GREATER_EQUAL : RenderComparisonFunction::LESS_EQUAL);
            SetDirtyValue(dirty, ps.stencilEnable, false);
            constexpr int32_t kColourBias = 4;
            if (g_capabilities.dynamicDepthBias)
                SetDirtyValue(g_dirtyStates.depthBias, g_depthBias, greater ? kColourBias : -kColourBias);
            else
                SetDirtyValue(dirty, ps.depthBias, greater ? kColourBias : -kColourBias);
            FlushRenderStateForRenderThread();
        }
        issue();
        ProfileDraw(args.profileVs, args.profilePs, indexCount != 0 ? indexCount : args.vertexCount);
        for (uint32_t slot = 0; slot < std::size(g_sharedConstants.fetchScale); slot++)
            if ((args.hostTexelOffsetSlots >> slot) & 1)
                SetDirtyValue(g_dirtyStates.sharedConstants, g_sharedConstants.fetchScale[slot], g_textures[slot] != nullptr ? g_textures[slot]->scale : 1.0f);

        if (dumpLight)
        {
            FrameDumpCopy("light_after", g_renderTarget, ScaledSize(g_renderTarget->width, g_renderTarget->scale), ScaledSize(g_renderTarget->height, g_renderTarget->scale));
            g_dirtyStates.renderTargetAndDepthStencil = true;
            g_frameDumpLightPending = false;
            LOGF_IMPL(Utility, "Xenos", "framedump: light ({} {} {}) lighting pass dumped", g_frameDumpLight[0], g_frameDumpLight[1], g_frameDumpLight[2]);
        }
        if (!g_frameDumpAfterPending.empty())
            FrameDumpAfterDraw();
    }


    // Debug screenshots: `touch <debug dir>/screenshot` writes the next presented frontbuffer to
    // <debug dir>/screenshot.ppm (read back a few frames later, once the GPU is done with it).
    static std::unique_ptr<RenderBuffer> g_readbackBuffer;
    static std::mutex g_debugSurfacesMutex;
    static std::unordered_map<uint32_t, GuestSurface*> g_debugSurfaces; // resolve destination -> source surface
    static std::unordered_map<uint32_t, GuestTexture*> g_debugTextures; // resolve destination -> texture
    static uint32_t g_readbackWidth, g_readbackHeight, g_readbackCountdown;
    static bool g_readbackIsFrontbuffer; // apply the display gamma ramp, like the presenter
    static RenderFormat g_readbackFormat;

    static float HalfToFloat(uint16_t h)
    {
        const uint32_t sign = (h >> 15) & 1, exponent = (h >> 10) & 0x1F, mantissa = h & 0x3FF;
        float value = exponent == 0 ? mantissa / 16777216.0f : (exponent == 31 ? 65504.0f : std::ldexp(1.0f + mantissa / 1024.0f, int(exponent) - 15));
        return sign ? -value : value;
    }

    static void WriteScreenshot()
    {
        const uint8_t* data = reinterpret_cast<const uint8_t*>(g_readbackBuffer->map());
        // Written under a temporary name and renamed when complete: readers (test scripts) wait for
        // screenshot.ppm and must not see a partial file (a 4K frame takes a while to write).
        FILE* file = OpenHostFile(Debug::Live("screenshot.ppm.tmp"), "wb");
        if (file != nullptr && data != nullptr)
        {
            fprintf(file, "P6\n%u %u\n255\n", g_readbackWidth, g_readbackHeight);
            const uint32_t bpp = RenderFormatSize(g_readbackFormat);
            std::vector<uint8_t> row(g_readbackWidth * 3);
            static const bool s_noGammaRamp = Debug::Get("NO_GAMMA_RAMP") != nullptr;
            uint32_t ramp[256];
            const bool useRamp = g_readbackIsFrontbuffer && !s_noGammaRamp && g_readbackFormat == RenderFormat::R8G8B8A8_UNORM && GpuCP::GetGammaRamp(ramp);
            double channelSum[3]{};
            float channelMin[3] = { 1e30f, 1e30f, 1e30f }, channelMax[3] = { -1e30f, -1e30f, -1e30f };
            // 8-bit RGBA readbacks (G-buffers) also get their alpha byte as screenshot-alpha.pgm.
            const bool writeAlpha = g_readbackFormat == RenderFormat::R8G8B8A8_UNORM && !g_readbackIsFrontbuffer;
            std::vector<uint8_t> alpha(writeAlpha ? size_t(g_readbackWidth) * g_readbackHeight : 0);
            for (uint32_t y = 0; y < g_readbackHeight; y++)
            {
                for (uint32_t x = 0; x < g_readbackWidth; x++)
                {
                    const uint8_t* texel = data + (size_t(y) * g_readbackWidth + x) * bpp;
                    if (writeAlpha)
                        alpha[size_t(y) * g_readbackWidth + x] = texel[3];
                    for (uint32_t c = 0; c < 3; c++)
                    {
                        float value;
                        if (g_readbackFormat == RenderFormat::R16G16B16A16_FLOAT)
                            value = HalfToFloat(reinterpret_cast<const uint16_t*>(texel)[c]);
                        else if (g_readbackFormat == RenderFormat::R16G16_FLOAT)
                            value = c < 2 ? HalfToFloat(reinterpret_cast<const uint16_t*>(texel)[c]) : 0.0f;
                        else if (g_readbackFormat == RenderFormat::R32_FLOAT)
                            value = c == 0 ? reinterpret_cast<const float*>(texel)[0] : 0.0f;
                        else
                            value = texel[c] / 255.0f;
                        row[x * 3 + c] = uint8_t(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
                        channelSum[c] += value;
                        channelMin[c] = std::min(channelMin[c], value);
                        channelMax[c] = std::max(channelMax[c], value);
                        if (value < 0.0f && bpp > 4) // float formats: mark negative (invalid) light magenta
                        {
                            row[x * 3 + 0] = 255;
                            row[x * 3 + 1] = 0;
                            row[x * 3 + 2] = 255;
                            break;
                        }
                    }
                }
                if (useRamp)
                {
                    for (uint32_t x = 0; x < g_readbackWidth; x++)
                        for (uint32_t c = 0; c < 3; c++)
                            row[x * 3 + c] = uint8_t(((ramp[row[x * 3 + c]] >> (20 - 10 * c)) & 0x3FF) * 255 / 1023);
                }
                fwrite(row.data(), 1, row.size(), file);
            }
            const double texels = double(g_readbackWidth) * g_readbackHeight;
            LOGF_IMPL(Utility, "Xenos", "screenshot written: {}x{} format {} avg ({:.4f} {:.4f} {:.4f}) min ({:.4f} {:.4f} {:.4f}) max ({:.4f} {:.4f} {:.4f})",
                g_readbackWidth, g_readbackHeight, int(g_readbackFormat), channelSum[0] / texels, channelSum[1] / texels, channelSum[2] / texels,
                channelMin[0], channelMin[1], channelMin[2], channelMax[0], channelMax[1], channelMax[2]);
            if (writeAlpha)
            {
                if (FILE* alphaFile = OpenHostFile(Debug::Live("screenshot-alpha.pgm"), "wb"))
                {
                    fprintf(alphaFile, "P5\n%u %u\n255\n", g_readbackWidth, g_readbackHeight);
                    fwrite(alpha.data(), 1, alpha.size(), alphaFile);
                    fclose(alphaFile);
                }
            }
        }
        if (file != nullptr)
        {
            fclose(file);
            std::error_code ec;
            std::filesystem::rename(Debug::Live("screenshot.ppm.tmp"), Debug::Live("screenshot.ppm"), ec);
        }
        // Single-channel float resolves (luminance chain): also the raw values.
        if (data != nullptr && g_readbackFormat == RenderFormat::R32_FLOAT)
        {
            if (FILE* raw = OpenHostFile(Debug::Live("screenshot.f32"), "wb"))
            {
                const uint32_t size[2] = { g_readbackWidth, g_readbackHeight };
                fwrite(size, 4, 2, raw);
                fwrite(data, 4, size_t(g_readbackWidth) * g_readbackHeight, raw);
                fclose(raw);
            }
        }
        // Half-float RGBA resolves (HDR scene, light buffer, reflection map): all four channels as
        // float32, unclamped (the .ppm clips at 1). Header: width, height (uint32).
        if (data != nullptr && g_readbackFormat == RenderFormat::R16G16B16A16_FLOAT)
        {
            if (FILE* raw = OpenHostFile(Debug::Live("screenshot-rgba.f32"), "wb"))
            {
                const uint32_t size[2] = { g_readbackWidth, g_readbackHeight };
                fwrite(size, 4, 2, raw);
                const uint16_t* halves = reinterpret_cast<const uint16_t*>(data);
                std::vector<float> row(size_t(g_readbackWidth) * 4);
                for (uint32_t y = 0; y < g_readbackHeight; y++)
                {
                    for (size_t i = 0; i < row.size(); i++)
                        row[i] = HalfToFloat(halves[size_t(y) * row.size() + i]);
                    fwrite(row.data(), 4, row.size(), raw);
                }
                fclose(raw);
            }
        }
        g_readbackBuffer->unmap();
        g_readbackBuffer.reset();
    }

    struct PresentArgs
    {
        GuestSurface* surface;
        uint32_t width, height; // presented region (top left) of the surface
        uint32_t frameIndex;    // g_frameIndex this present ends (the lum probe's f<n>, as in the other logs)
    };

    static void ProcPresentSurface(const RenderCommand& cmd)
    {
        const auto& presentArgs = *reinterpret_cast<const PresentArgs*>(cmd.xenos.args);
        g_presentSurface = presentArgs.surface;
        g_presentWidth = presentArgs.width;
        g_presentHeight = presentArgs.height;

        if (g_readbackBuffer != nullptr && --g_readbackCountdown == 0)
            WriteScreenshot();

        // Diagnostic: RELIBERTY_XENOS_LUM_PROBE logs per frame the scene luminance (mean of the 320x180
        // luminance resolve), the measured current luminance and the two adapted luminance textures.
        {
            static const bool s_lumProbe = Debug::Get("XENOS_LUM_PROBE") != nullptr;
            static constexpr uint32_t probeAddresses[7] = { 0x196C9000, 0x1BBDE000, 0x1BBDF000, 0x1BBE0000, 0x19705000, 0x19714000, 0x19720000 };
            struct ProbeSlot { std::unique_ptr<RenderBuffer> buffers[7]; uint32_t texels[7]{}; uint32_t widths[7]{}; float scales[7]{}; uint32_t frame = 0; bool pending = false; };
            static ProbeSlot s_slots[NUM_FRAMES + 2];
            static uint32_t s_probeFrame = 0;
            if (s_lumProbe)
            {
                auto& slot = s_slots[++s_probeFrame % (NUM_FRAMES + 2)];
                if (slot.pending)
                {
                    float values[7]{};
                    // Thirds of the 320x180 scene luminance: a light that drops for one frame only
                    // covers part of the screen, so the whole-scene mean can hide it.
                    float thirds[3]{};
                    for (uint32_t i = 0; i < 7; i++)
                    {
                        if (slot.buffers[i] == nullptr)
                            continue;
                        const float* data = reinterpret_cast<const float*>(slot.buffers[i]->map());
                        if (data != nullptr)
                        {
                            if (i == 6) { const uint32_t n = ScaledSize(5, std::max(1.0f, slot.scales[i])); double sum = 0; for (uint32_t y = 0; y < n; y++) for (uint32_t x = 0; x < n; x++) sum += data[y * slot.widths[i] + x]; values[i] = float(sum / (n * n)); }
                            else if (i == 0)
                            {
                                const uint32_t width = std::max(1u, slot.widths[i]);
                                double sum = 0, third[3]{};
                                uint32_t thirdCount[3]{};
                                for (uint32_t t = 0; t < slot.texels[i]; t++)
                                {
                                    sum += data[t];
                                    const uint32_t column = std::min(2u, (t % width) * 3 / width);
                                    third[column] += data[t];
                                    ++thirdCount[column];
                                }
                                values[i] = float(sum / std::max(1u, slot.texels[i]));
                                for (uint32_t c = 0; c < 3; c++)
                                    thirds[c] = float(third[c] / std::max(1u, thirdCount[c]));
                            }
                            else if (i >= 4) { double sum = 0; for (uint32_t t = 0; t < slot.texels[i]; t++) sum += data[t]; values[i] = float(sum / std::max(1u, slot.texels[i])); }
                            else values[i] = data[0];
                        }
                        slot.buffers[i]->unmap();
                    }
                    LOGF_IMPL(Utility, "Xenos", "lum probe f{}: scene {:.3f} current {:.3f} adaptedDF {:.3f} adaptedE0 {:.3f} s160 {:.3f} s80 {:.3f} s5 {:.3f} thirds {:.3f} {:.3f} {:.3f}", slot.frame, values[0], values[1], values[2], values[3], values[4], values[5], values[6], thirds[0], thirds[1], thirds[2]);
                    // Flag a third that falls below its recent median while the scene goes on: the
                    // shape of a light dropping out for one frame (loading screens show up too).
                    static float s_history[3][5]{};
                    static uint32_t s_historyCount = 0;
                    if (thirds[0] > 0.0f && thirds[1] > 0.0f && thirds[2] > 0.0f)
                    {
                        static constexpr const char* kThirds[3] = { "left", "center", "right" };
                        for (uint32_t c = 0; c < 3 && s_historyCount >= 5; c++)
                        {
                            float sorted[5];
                            std::copy(std::begin(s_history[c]), std::end(s_history[c]), sorted);
                            std::sort(sorted, sorted + 5);
                            if (sorted[2] > 0.05f && thirds[c] < sorted[2] * 0.85f)
                                LOGF_IMPL(Utility, "Xenos", "lum dip f{}: {} third {:.3f}, median of the last 5 frames {:.3f}", slot.frame, kThirds[c], thirds[c], sorted[2]);
                        }
                        for (uint32_t c = 0; c < 3; c++)
                            s_history[c][s_historyCount % 5] = thirds[c];
                        ++s_historyCount;
                    }
                    slot.pending = false;
                }
                std::lock_guard lock(g_debugSurfacesMutex);
                for (uint32_t i = 0; i < 7; i++)
                {
                    slot.buffers[i].reset();
                    auto it = g_debugTextures.find(probeAddresses[i]);
                    if (it == g_debugTextures.end() || it->second->format != RenderFormat::R32_FLOAT)
                        continue;
                    GuestTexture* texture = it->second;
                    if (auto* source = texture->sourceSurface; source != nullptr && PopulateBarriersForStretchRect(source, nullptr))
                    {
                        FlushBarriers();
                        ExecutePendingStretchRectCommands(source, nullptr);
                    }
                    const uint32_t hostWidth = ScaledSize(texture->width, texture->scale), hostHeight = ScaledSize(texture->height, texture->scale);
                    slot.texels[i] = hostWidth * hostHeight;
                    slot.widths[i] = hostWidth;
                    slot.scales[i] = texture->scale;
                    slot.buffers[i] = ::g_device->createBuffer(RenderBufferDesc::ReadbackBuffer(uint64_t(slot.texels[i]) * 4));
                    AddBarrier(texture, RenderTextureLayout::COPY_SOURCE);
                    FlushBarriers();
                    g_commandLists[g_frame]->copyTextureRegion(
                        RenderTextureCopyLocation::PlacedFootprint(slot.buffers[i].get(), texture->format, hostWidth, hostHeight, 1, hostWidth, 0),
                        RenderTextureCopyLocation::Subresource(texture->texture, 0));
                    slot.pending = true;
                }
                slot.frame = presentArgs.frameIndex;
            }
        }

        std::error_code ec;
        GuestSurface* requested = nullptr;
        GuestTexture* requestedTexture = nullptr;
        bool requestedScreenshot = false;
        if (g_presentSurface != nullptr && g_readbackBuffer == nullptr && Debug::LiveExists("screenshot"))
        {
            // Empty file: the frontbuffer. Otherwise a hex resolve destination address to dump.
            std::ifstream in(Debug::Live("screenshot"));
            std::string text;
            in >> text;
            in.close();
            std::filesystem::remove(Debug::Live("screenshot").c_str(), ec);
            requestedScreenshot = true;
            requested = g_presentSurface;
            // Which final (tone mapping) pass made this frame: screenshot.txt next to the image.
            if (FILE* info = OpenHostFile(Debug::Live("screenshot.txt"), "w"))
            {
                fprintf(info, "frame %u final %s\n", g_frameIndex, g_lastFinalPass);
                fclose(info);
            }
            if (!text.empty())
            {
                const uint32_t rawAddress = uint32_t(strtoul(text.c_str(), nullptr, 16));
                const uint32_t address = rawAddress & 0x1FFFF000;
                std::lock_guard lock(g_debugSurfacesMutex);
                auto it = g_debugTextures.find(address);
                requestedTexture = it != g_debugTextures.end() ? it->second : nullptr;
                // <address>1: the depth-as-color copy of a depth resolve.
                if (auto derived = g_depthAsColorDebug.find(address | 1); (rawAddress & 1) && derived != g_depthAsColorDebug.end())
                    requestedTexture = derived->second;
                requested = nullptr;
                LOGF_IMPL(Utility, "Xenos", "screenshot of resolve 0x{:08X}: {}", address, requestedTexture != nullptr ? "found" : "unknown address");
                if (requestedTexture == nullptr)
                {
                    for (auto& [known, texture] : g_debugTextures)
                        LOGF_IMPL(Utility, "Xenos", "  resolve texture 0x{:08X}: {}x{} format {}", known, texture->width, texture->height, int(texture->format));
                }
            }
        }
        if (requestedScreenshot && requestedTexture != nullptr && !RenderFormatIsDepth(requestedTexture->format))
        {
            // Resolved texture: make sure a pending copy from its source surface has run.
            if (auto* source = requestedTexture->sourceSurface; source != nullptr && PopulateBarriersForStretchRect(source, nullptr))
            {
                FlushBarriers();
                ExecutePendingStretchRectCommands(source, nullptr);
            }
            auto* texture = requestedTexture;
            g_readbackWidth = ScaledSize(texture->width, texture->scale);
            g_readbackHeight = ScaledSize(texture->height, texture->scale);
            g_readbackFormat = texture->format;
            g_readbackIsFrontbuffer = false;
            g_readbackBuffer = ::g_device->createBuffer(RenderBufferDesc::ReadbackBuffer(uint64_t(g_readbackWidth) * g_readbackHeight * RenderFormatSize(texture->format)));
            AddBarrier(texture, RenderTextureLayout::COPY_SOURCE);
            FlushBarriers();
            g_commandLists[g_frame]->copyTextureRegion(
                RenderTextureCopyLocation::PlacedFootprint(g_readbackBuffer.get(), texture->format, g_readbackWidth, g_readbackHeight, 1, g_readbackWidth, 0),
                RenderTextureCopyLocation::Subresource(texture->texture, 0));
            g_readbackCountdown = NUM_FRAMES + 2;
        }
        else if (requestedScreenshot && requested != nullptr && !RenderFormatIsDepth(requested->format))
        {
            auto* surface = requested;
            const uint32_t hostWidth = ScaledSize(surface->width, surface->scale), hostHeight = ScaledSize(surface->height, surface->scale);
            g_readbackWidth = hostWidth;
            g_readbackHeight = hostHeight;
            // The frontbuffer: only its top rows are the picture (rows are read at full width).
            if (surface == g_presentSurface && g_presentHeight != 0 && g_presentWidth == surface->width)
                g_readbackHeight = std::min(g_readbackHeight, ScaledSize(g_presentHeight, surface->scale));
            g_readbackFormat = surface->format;
            g_readbackIsFrontbuffer = surface == g_presentSurface;
            g_readbackBuffer = ::g_device->createBuffer(RenderBufferDesc::ReadbackBuffer(uint64_t(hostWidth) * hostHeight * RenderFormatSize(surface->format)));
            AddBarrier(surface, RenderTextureLayout::COPY_SOURCE);
            FlushBarriers();
            g_commandLists[g_frame]->copyTextureRegion(
                RenderTextureCopyLocation::PlacedFootprint(g_readbackBuffer.get(), surface->format, hostWidth, hostHeight, 1, hostWidth, 0),
                RenderTextureCopyLocation::Subresource(surface->texture, 0));
            g_readbackCountdown = NUM_FRAMES + 2;
        }

        // Frame dumps (see FrameDumpCopy): write a finished dump, end an armed frame with its
        // resolve-texture items, or arm the next frame.
        if (g_frameDumpCountdown != 0 && --g_frameDumpCountdown == 0)
        {
            const std::filesystem::path dir = Debug::Live("framedump");
            std::filesystem::create_directories(dir, ec);
            for (auto& item : g_frameDumpItems)
            {
                const uint8_t* data = reinterpret_cast<const uint8_t*>(item.buffer->map());
                const uint32_t bpp = RenderFormatSize(item.format);
                if (data != nullptr)
                {
                    if (FILE* raw = OpenHostFile((dir / (item.label + ".raw")), "wb"))
                    {
                        fwrite(data, 1, size_t(item.width) * item.height * bpp, raw);
                        fclose(raw);
                    }
                    if (FILE* info = OpenHostFile((dir / (item.label + ".txt")), "w"))
                    {
                        fprintf(info, "%u %u %s %u frame %u\n", item.width, item.height, FrameDumpFormatName(item.format), bpp, g_frameDumpFrame);
                        fclose(info);
                    }
                }
                item.buffer->unmap();
            }
            LOGF_IMPL(Utility, "Xenos", "framedump of frame {}: {} items written", g_frameDumpFrame, g_frameDumpItems.size());
            g_frameDumpItems.clear();
            std::filesystem::remove(Debug::Live("framedump.busy"), ec);
        }
        if (!g_frameDumpRequests.empty())
        {
            for (const std::string& request : g_frameDumpRequests)
            {
                if (request.rfind("after ", 0) == 0 || request.rfind("light ", 0) == 0)
                    continue;
                if (request.rfind("mips ", 0) == 0)
                {
                    const uint32_t base = uint32_t(strtoul(request.c_str() + 5, nullptr, 16)) & 0x1FFFF000;
                    std::pair<GuestTexture*, uint32_t> entry{ nullptr, 0 };
                    {
                        std::lock_guard lock(g_debugMippedMutex);
                        if (auto it = g_debugMipped.find(base); it != g_debugMipped.end())
                            entry = it->second;
                    }
                    if (entry.first == nullptr)
                        LOGF_IMPL(Utility, "Xenos", "framedump {}: no mipped resolve at that address", request);
                    for (uint32_t level = 0; level < entry.second; level++)
                    {
                        GuestTexture* texture = entry.first;
                        const uint32_t w = std::max(1u, ScaledSize(texture->width, texture->scale) >> level), h = std::max(1u, ScaledSize(texture->height, texture->scale) >> level);
                        FrameDumpCopy(fmt::format("mips_{:08X}_{}", base, level), texture, w, h, level);
                    }
                    continue;
                }
                const uint32_t rawAddress = uint32_t(strtoul(request.c_str(), nullptr, 16));
                const uint32_t address = rawAddress & 0x1FFFF000;
                GuestTexture* texture = nullptr;
                {
                    std::lock_guard lock(g_debugSurfacesMutex);
                    auto it = g_debugTextures.find(address);
                    texture = it != g_debugTextures.end() ? it->second : nullptr;
                    if (auto derived = g_depthAsColorDebug.find(address | 1); (rawAddress & 1) && derived != g_depthAsColorDebug.end())
                        texture = derived->second;
                }
                if (texture == nullptr)
                {
                    LOGF_IMPL(Utility, "Xenos", "framedump {}: unknown resolve address", request);
                    continue;
                }
                if (auto* source = texture->sourceSurface; source != nullptr && PopulateBarriersForStretchRect(source, nullptr))
                {
                    FlushBarriers();
                    ExecutePendingStretchRectCommands(source, nullptr);
                }
                FrameDumpCopy(fmt::format("{:08X}", rawAddress), texture, ScaledSize(texture->width, texture->scale), ScaledSize(texture->height, texture->scale));
            }
            for (const std::string& name : g_frameDumpAfterPending)
                LOGF_IMPL(Utility, "Xenos", "framedump: no draw with pixel shader '{}' in frame {}", name, g_frameIndex);
            if (g_frameDumpLightPending)
                LOGF_IMPL(Utility, "Xenos", "framedump: no lighting pass of a light at ({} {} {}) in frame {}", g_frameDumpLight[0], g_frameDumpLight[1], g_frameDumpLight[2], g_frameIndex);
            g_frameDumpLightPending = false;
            g_frameDumpAfterPending.clear();
            g_frameDumpRequests.clear();
            g_frameDumpFrame = g_frameIndex;
            g_frameDumpCountdown = NUM_FRAMES + 2;
        }
        else if (Debug::kEnabled && g_frameDumpCountdown == 0 && Debug::LiveExists("framedump.request"))
        {
            std::ifstream in(Debug::Live("framedump.request"));
            for (std::string line; std::getline(in, line);)
            {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                    line.pop_back();
                if (line.empty())
                    continue;
                if (line.rfind("after ", 0) == 0)
                    g_frameDumpAfterPending.push_back(line.substr(6));
                if (line.rfind("light ", 0) == 0 &&
                    sscanf(line.c_str() + 6, "%f %f %f", &g_frameDumpLight[0], &g_frameDumpLight[1], &g_frameDumpLight[2]) == 3)
                    g_frameDumpLightPending = true;
                g_frameDumpRequests.push_back(line);
            }
            in.close();
            std::filesystem::remove(Debug::Live("framedump.request"), ec);
            if (FILE* busy = OpenHostFile(Debug::Live("framedump.busy"), "w"))
                fclose(busy);
            LOGF_IMPL(Utility, "Xenos", "framedump: {} requests armed for the next frame", g_frameDumpRequests.size());
        }

        if (g_presentSurface != nullptr)
        {
            AddBarrier(g_presentSurface, RenderTextureLayout::SHADER_READ);
            FlushBarriers();
        }
    }

    // ---------------------------------------------------------------------------------------
    // Command processor side.
    // ---------------------------------------------------------------------------------------
    static void EnsureDevice()
    {
        if (g_device == nullptr)
        {
            g_device = g_userHeap.AllocPhysical<GuestDevice>();
            memset(reinterpret_cast<void*>(g_device), 0, sizeof(GuestDevice));
        }
    }

    static GuestTexture* GetResolveTexture(uint32_t destBase, GuestSurface* surface, uint32_t width, uint32_t height, bool guestResolution = false)
    {
        const uint64_t textureKey = (uint64_t(destBase) << 32) ^ (uint64_t(width) << 20) ^
            (uint64_t(height) << 8) ^ uint64_t(surface->format) ^ (guestResolution ? (1ull << 62) : 0);
        auto& texture = g_resolveTextures[textureKey];
        if (texture == nullptr)
        {
            // The sun shadow map (the 1280x1280 R32F resolve of shadowsmartblit/10) and its depth
            // resolve take the scale of the surface they come from: the sun shadow pass is drawn at
            // the map's scale (ShadowMapScale, issue #48), into stand-ins when that is not the
            // scene's. Planar reflections (surfaces drawn with a user clip plane, issue #28) stay at
            // guest resolution: the mirror shader blurs its 320x180 reflection with 4 taps one guest
            // texel apart, smooth on the console's bilinear but 4 sharp copies of every edge on a
            // scaled texture. The resolve averages each k x k block, like the console's 4x MSAA
            // resolve. The post-processing chain (issue #14) has the same problem: its blurs
            // (rage_postfx/8 and /9, 7 taps one guest texel apart) expect a 320x180 image with the
            // detail of 320x180 texels; on a scaled one every bright edge became 7 copies k host
            // pixels apart (stripes, crosses around lights). Its downsample resolves and the
            // resolves of its reduction passes (Resolve) stay at guest resolution.
            const float k = surface->scale;
            const bool integerScale = k == 2.0f || k == 3.0f || k == 4.0f;
            const float scale = guestResolution && integerScale ? 1.0f : surface->scale;
            texture = g_userHeap.AllocPhysical<GuestTexture>(ResourceType::Texture);
            // Depth resolves are written by video.cpp's depth copy pass (a depth attachment) and
            // sampled through a depth-aspect view, which plume derives from DEPTH_TARGET.
            RenderTextureDesc desc = RenderTextureDesc::Texture2D(ScaledSize(width, scale), ScaledSize(height, scale), 1, surface->format,
                RenderFormatIsDepth(surface->format) ? RenderTextureFlag::DEPTH_TARGET : RenderTextureFlag::RENDER_TARGET);
            texture->textureHolder = ::g_device->createTexture(desc);
            texture->texture = texture->textureHolder.get();
            texture->width = width;
            texture->height = height;
            texture->scale = scale;
            texture->format = surface->format;
            texture->viewDimension = RenderTextureViewDimension::TEXTURE_2D;
            RenderTextureViewDesc viewDesc;
            viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
            viewDesc.format = surface->format;
            viewDesc.mipLevels = 1;
            texture->textureView = texture->texture->createTextureView(viewDesc);
            texture->descriptorIndex = g_textureDescriptorAllocator.allocate();
            g_textureDescriptorSet->setTexture(texture->descriptorIndex, texture->texture, RenderTextureLayout::SHADER_READ, texture->textureView.get());
            texture->AddRef();
        }
        return texture;
    }

    // ---------------------------------------------------------------------------------------
    // Predicated tiling dedup. GTA IV renders its 2x MSAA G-buffer pass in 3 screen tiles by
    // replaying the same indirect buffer once per tile (bin select), every draw predicated for all
    // tiles. Host surfaces are full size, so the first tile is translated with its tile clipping
    // (scissor, resolve and clear rectangles) widened to all tiles, and the packets the later tiles
    // replay are skipped. If a later tile has a packet the first did not (an object predicated out
    // of the first tile), the rest of that pass runs per tile as before.
    // ---------------------------------------------------------------------------------------
    static bool g_tileWiden = false;
    static RenderRect g_tileUnion;
    static uint64_t g_tileFirst = ~0ull, g_tileLast = ~0ull;
    static std::vector<uint64_t> g_tileSelects;
    static bool g_tileDedupActive = false;
    static bool g_tileFirstResolved = false;
    static std::unordered_set<uint32_t> g_tileExecuted;
    static std::unordered_set<uint64_t> g_tileClears; // signatures of clears done widened in the first tile
    static std::unordered_map<uint64_t, std::vector<uint64_t>> g_tilePatterns; // first select -> selects of its last pass
    static std::unordered_map<uint64_t, RenderRect> g_tileScissors;            // select -> union of its window scissors
    static std::atomic<uint32_t> g_tileSkipped{ 0 }, g_tileFallbacks{ 0 };

    static void EndTilePass()
    {
        if (g_tileFirst != ~0ull)
        {
            auto& pattern = g_tilePatterns[g_tileFirst];
            if (pattern != g_tileSelects)
            {
                std::string text;
                for (uint64_t tile : g_tileSelects)
                    text += fmt::format(" {:X}", tile);
                LOGF_IMPL(Utility, "Xenos", "tile pattern:{}", text);
            }
            pattern = g_tileSelects;
        }
        g_tileFirst = g_tileLast = ~0ull;
        g_tileSelects.clear();
        g_tileExecuted.clear();
        g_tileClears.clear();
        g_tileDedupActive = false;
    }

    static void StartTilePass(uint64_t select)
    {
        g_tileFirst = g_tileLast = select;
        g_tileSelects.assign(1, select);
        g_tileExecuted.clear();
        g_tileClears.clear();
        g_tileFirstResolved = false;
        g_tileDedupActive = false;
        auto it = g_tilePatterns.find(select);
        if (it == g_tilePatterns.end() || it->second.size() < 2)
            return;
        bool first = true;
        for (uint64_t tile : it->second)
        {
            auto scissor = g_tileScissors.find(tile);
            if (scissor == g_tileScissors.end())
                return;
            if (first)
                g_tileUnion = scissor->second;
            else
            {
                g_tileUnion.left = std::min(g_tileUnion.left, scissor->second.left);
                g_tileUnion.top = std::min(g_tileUnion.top, scissor->second.top);
                g_tileUnion.right = std::max(g_tileUnion.right, scissor->second.right);
                g_tileUnion.bottom = std::max(g_tileUnion.bottom, scissor->second.bottom);
            }
            first = false;
        }
        g_tileDedupActive = true;
    }

    // The predicated tile being drawn, ~0 outside predicated tiling. D3D selects all bins with the
    // low word set to 0xFFFFFFFF (the high word is 0 then).
    static uint64_t CurrentTileSelect()
    {
        const uint64_t select = GpuCP::GetBinSelect();
        return uint32_t(select) == 0xFFFFFFFFu ? ~0ull : select;
    }

    static void NoteTileScissor()
    {
        const uint64_t select = CurrentTileSelect();
        if (select == ~0ull)
            return;
        const uint32_t tl = Reg(PA_SC_WINDOW_SCISSOR_TL), br = Reg(PA_SC_WINDOW_SCISSOR_BR);
        const RenderRect rect(int32_t(tl & 0x7FFF), int32_t((tl >> 16) & 0x7FFF), int32_t(br & 0x7FFF), int32_t((br >> 16) & 0x7FFF));
        auto [it, inserted] = g_tileScissors.try_emplace(select, rect);
        if (!inserted)
        {
            it->second.left = std::min(it->second.left, rect.left);
            it->second.top = std::min(it->second.top, rect.top);
            it->second.right = std::max(it->second.right, rect.right);
            it->second.bottom = std::max(it->second.bottom, rect.bottom);
        }
    }

    // Returns false when the packet is a later tile's replay of one already translated widened.
    static bool TileDedupBegin(const GpuCP::DrawInfo& info)
    {
        g_tileWiden = false;
        static const bool s_disabled = Debug::Get("XENOS_NO_TILE_DEDUP") != nullptr;
        const uint64_t select = CurrentTileSelect();
        if (select == ~0ull)
        {
            if (g_tileFirst != ~0ull)
                EndTilePass();
            return true;
        }
        if (g_tileFirst == ~0ull)
            StartTilePass(select);
        else if (select != g_tileLast)
        {
            if (std::find(g_tileSelects.begin(), g_tileSelects.end(), select) != g_tileSelects.end())
            {
                EndTilePass(); // a tile repeats: the next pass started
                StartTilePass(select);
            }
            else
            {
                g_tileSelects.push_back(select);
            }
            g_tileLast = select;
        }
        NoteTileScissor();
        if (s_disabled || !g_tileDedupActive || info.packetAddress == 0)
            return true;
        // What a tile replay contains, and how each kind is handled:
        // - scene draws (replayed from the same buffer): translated once in the first tile with the
        //   tile clipping widened, skipped in the others. Only until the first tile's first resolve:
        //   later draws may reuse EDRAM that other tiles have not resolved yet.
        // - D3D clears (rect list with D3D's internal shaders, one per tile with its own packet): the
        //   first tile's clear is widened to every tile, the others are skipped.
        // - resolves and other rect lists (per-tile packets with the tile's rectangle): per tile.
        const bool resolve = (Reg(RB_MODECONTROL) & 7) == 6;
        const bool clear = !resolve && info.vertexShaderAddress == 0 && info.pixelShaderAddress == 0 && info.primitiveType == 8 && info.count == 3;
        if (resolve || (!clear && info.primitiveType == 8))
        {
            if (select == g_tileFirst)
                g_tileFirstResolved |= resolve;
            return true;
        }
        uint64_t clearSignature = 0;
        if (clear)
        {
            const uint32_t words[6] = { Reg(RB_SURFACE_INFO), Reg(RB_DEPTH_INFO), Reg(RB_COLOR_INFO), Reg(RB_COLOR_MASK), Reg(RB_DEPTHCONTROL),
                Reg(RB_MODECONTROL) };
            clearSignature = XXH3_64bits(words, sizeof(words));
        }
        if (select == g_tileFirst)
        {
            if (g_tileFirstResolved)
                return true; // per tile from here on (not recorded, so the other tiles run it too)
            if (clear)
                g_tileClears.insert(clearSignature);
            else
                g_tileExecuted.insert(info.packetAddress);
            g_tileWiden = true;
            return true;
        }
        if (clear ? g_tileClears.count(clearSignature) != 0 : g_tileExecuted.count(info.packetAddress) != 0)
        {
            ++g_tileSkipped;
            return false;
        }
        // A scene draw only in a later tile (predicated out of the first): draw it for this tile.
        if (!clear)
        {
            ++g_tileFallbacks;
            return true;
        }
        // Not in the first tile: run the rest of this pass per tile.
        ++g_tileFallbacks;
        static uint32_t s_logged = 0;
        if (s_logged++ < 5)
            LOGF_IMPL(Utility, "Xenos", "tile dedup: packet 0x{:08X} only in tile {:X} (first {:X}), pass runs per tile: vs 0x{:08X} ps 0x{:08X} prim {} count {} mode {} colormask 0x{:X} depthctl 0x{:08X} surface 0x{:X}",
                info.packetAddress, select, g_tileFirst, info.vertexShaderAddress, info.pixelShaderAddress, info.primitiveType, info.count,
                Reg(RB_MODECONTROL) & 7, Reg(RB_COLOR_MASK), Reg(RB_DEPTHCONTROL), Reg(RB_SURFACE_INFO));
        g_tileDedupActive = false;
        return true;
    }

    static void Resolve()
    {
        FlushTwinClears(-1); // the resolve may read the cleared area
        const uint32_t copyControl = Reg(RB_COPY_CONTROL);
        const uint32_t source = copyControl & 7;
        const bool fromDepth = source == 4;
        GuestSurface* surface = fromDepth ? GetDepthSurface() : GetColorSurface(source);
        if (surface == nullptr)
            return;
        const uint32_t tl = Reg(PA_SC_WINDOW_SCISSOR_TL), br = Reg(PA_SC_WINDOW_SCISSOR_BR);
        const RenderRect rect(int32_t(tl & 0x7FFF), int32_t((tl >> 16) & 0x7FFF), int32_t(br & 0x7FFF), int32_t((br >> 16) & 0x7FFF));
        // The sun shadow pass (issue #48): the depth resolve of the whole square map ends the
        // casters, the colour resolve of the R32F map ends the pass. When the pass drew into
        // stand-ins, these resolves read them; scene resolves of the same EDRAM are 1280x720.
        const bool shadowDepthResolve = g_sunShadowPass == SunShadowPass::Casters && fromDepth && surface == g_sunShadowDepth &&
            IsFullShadowRect(surface, rect);
        const bool shadowMapResolve = g_sunShadowPass == SunShadowPass::Conversion && !fromDepth &&
            surface->format == RenderFormat::R32_FLOAT && IsFullShadowRect(surface, rect);
        if (shadowDepthResolve || shadowMapResolve)
        {
            g_sunShadowPass = shadowDepthResolve ? SunShadowPass::Conversion : SunShadowPass::Done;
            if (auto it = g_shadowTargets.find(surface); ShadowSeparate() && it != g_shadowTargets.end())
                surface = it->second;
        }

        uint32_t destBase = Reg(RB_COPY_DEST_BASE) & 0x1FFFFFFF;
        if (g_frameSummaryEnabled && destBase >= 0x19471000 && destBase <= 0x19519000)
            ++g_frameSummary.reflectionResolves;
        const uint32_t copyCommand = (copyControl >> 20) & 3;
        const bool copy = destBase != 0 && copyCommand != 3;
        const bool clearColor = (copyControl >> 8) & 1;
        const bool clearDepth = (copyControl >> 9) & 1;

        // Copy and clear only this tile's rectangle (the window scissor, in screen space). Depth goes
        // the same way: a whole-surface copy per tile would pick up the previous tiles' clears.
        ResolveArgs args{};
        args.surface = surface;
        args.copy = copy;
        args.rect = rect;

        // Each predicated tile resolves to the address of its first row inside the destination
        // texture; the texture itself starts tileTop rows earlier.
        uint32_t textureBase = destBase;
        if (copy && args.rect.top > 0)
        {
            const uint32_t destFormat = (Reg(RB_COPY_DEST_INFO) >> 7) & 0x3F;
            uint32_t bytesPerPixel = 4;
            switch (destFormat)
            {
            case 26: case 32: case 37: bytesPerPixel = 8; break;  // 16_16_16_16(_FLOAT), 32_32_FLOAT
            case 38: bytesPerPixel = 16; break;                   // 32_32_32_32_FLOAT
            case 2: bytesPerPixel = 1; break;                     // 8
            case 10: case 24: case 30: bytesPerPixel = 2; break;  // 8_8, 16, 16_FLOAT
            }
            const uint32_t destPitch = Reg(RB_COPY_DEST_PITCH) & 0x3FFF;
            const uint32_t offset = uint32_t(args.rect.top) * destPitch * bytesPerPixel;
            if (offset <= destBase)
                textureBase = destBase - offset;
        }
        destBase = textureBase;
        // The destination's real size (EDRAM surfaces have no height; host surfaces are square):
        // RB_COPY_DEST_PITCH holds the pitch and, per tile, the rows from the tile's top down.
        const uint32_t destPitchRegister = Reg(RB_COPY_DEST_PITCH);
        uint32_t textureWidth = destPitchRegister & 0x3FFF;
        uint32_t textureHeight = ((destPitchRegister >> 16) & 0x3FFF) + uint32_t(std::max<int32_t>(args.rect.top, 0));
        if (textureWidth == 0 || textureWidth > surface->width)
            textureWidth = surface->width;
        if (textureHeight == 0 || textureHeight > surface->height)
            textureHeight = surface->height;
        // GTA IV downsamples by resolving a 1x surface through a 4x MSAA view of the same EDRAM
        // (half the pitch, 2x2 samples per pixel) with sample averaging. Host surfaces are keyed by
        // pitch, so take the data from the 1x surface when it holds the newer content.
        const uint32_t msaa = (Reg(RB_SURFACE_INFO) >> 16) & 3;
        if (copy && !fromDepth && msaa == 2)
        {
            auto it = g_surfaces.find(ColorSurfaceKey(source, (Reg(RB_SURFACE_INFO) & 0x3FFF) * 2));
            if (it != g_surfaces.end() && it->second != nullptr && LastSurfaceWrite(it->second) > LastSurfaceWrite(surface))
            {
                args.downsampleSource = it->second;
                args.sampleSelect = (copyControl >> 4) & 7;
                ++g_downsampleResolves;
            }
        }

        // Resolves kept at guest resolution (GetResolveTexture): planar reflections and the
        // downsamples average each texel's block (the console's 4x MSAA resolve averages too).
        // Surfaces a reduction pass drew last take the host texel at each guest texel's sample
        // position: the pass computed it from guest-resolution inputs exactly as the console does
        // (rage_postfx/8 at 3x: 0.03 % from the pass emulated at 320x180; the block average is a
        // softer image, 1.8 %). RELIBERTY_XENOS_POSTFX_SCALED=1: the post-processing chain stays
        // scaled (old behaviour, A/B).
        static const bool s_reflectionScaled = Debug::Get("XENOS_REFLECTION_SCALED") != nullptr;
        static const bool s_postFxScaled = Debug::Get("XENOS_POSTFX_SCALED") != nullptr;
        const bool reflection = !s_reflectionScaled && g_clipPlaneSurfaces.count(surface) != 0;
        const bool downsample = !s_postFxScaled && args.downsampleSource != nullptr;
        const bool reduction = !s_postFxScaled && !reflection && !downsample && g_reductionSurfaces.count(surface) != 0;
        args.guestResolution = copy && !fromDepth && (reflection || downsample || reduction);
        args.guestSample = reduction;
        args.texture = copy ? GetResolveTexture(destBase, surface, textureWidth, textureHeight, args.guestResolution) : nullptr;
        if (args.texture != nullptr && args.texture->scale == surface->scale)
            args.guestResolution = false; // non-integer scale: plain scaled copy
        if (args.guestResolution && !reflection)
            g_reductionTextures.insert(args.texture);

        // Temporal AA (issue #47): a depth resolve texture keeps the view matrices of the depth
        // surface it resolves, so the composite that samples it finds them (by texture, the way
        // the composite's slots are bound).
        if (fromDepth && copy && args.texture != nullptr && g_temporalAA)
        {
            auto it = g_taaViews.find(surface);
            if (it != g_taaViews.end())
            {
                TaaView& view = g_taaViewByTexture[args.texture] = it->second;
                const auto material = g_taaMaterials.find(surface);
                view.material = material != g_taaMaterials.end() ? material->second : nullptr;
            }
        }

        const uint32_t destInfo = Reg(RB_COPY_DEST_INFO);
        args.expBias = int32_t((destInfo >> 16) << 26) >> 26;
        if (!fromDepth)
        {
            static constexpr uint32_t infoRegisters[4] = { RB_COLOR_INFO, 0x2003, 0x2004, 0x2005 };
            static const bool s_noResolveClamp = Debug::Get("XENOS_NO_7E3_RESOLVE_CLAMP") != nullptr;
            const uint32_t format = (Reg(infoRegisters[source & 3]) >> 16) & 0xF;
            args.clamp7e3 = (format == 3 || format == 12) && !s_noResolveClamp;
        }

        static const bool s_noColorClears = Debug::Get("XENOS_NO_COLOR_CLEARS") != nullptr;
        args.clearColor = clearColor && !s_noColorClears && !fromDepth; // the source surface is cleared as color
        static const bool s_keepDepth = Debug::Get("XENOS_KEEP_DEPTH_ON_RESOLVE") != nullptr;
        args.clearDepth = clearDepth && !s_keepDepth;
        args.depth = args.clearDepth ? GetDepthSurface() : nullptr;
        const uint32_t color = Reg(RB_COLOR_CLEAR);
        args.color[0] = float((color >> 16) & 0xFF) / 255.0f;
        args.color[1] = float((color >> 8) & 0xFF) / 255.0f;
        args.color[2] = float(color & 0xFF) / 255.0f;
        args.color[3] = float(color >> 24) / 255.0f;
        const uint32_t depth = Reg(RB_DEPTH_CLEAR);
        args.z = float(depth >> 8) / float(0xFFFFFF);
        args.stencil = depth & 0xFF;

        static uint32_t s_logged = 0;
        if (g_debug && s_logged < 40 && (Reg(RB_SURFACE_INFO) & 0x30000) != 0)
        {
            ++s_logged;
            LOGF_IMPL(Utility, "Xenos", "resolve src{} -> 0x{:08X} rect ({},{})-({},{}) winoff {:08X} copy {} clear {}/{} destpitch {:08X}",
                source, destBase, args.rect.left, args.rect.top, args.rect.right, args.rect.bottom, Reg(PA_SC_WINDOW_OFFSET),
                copy, clearColor, clearDepth, Reg(RB_COPY_DEST_PITCH));
        }

        if (TraceFrame())
            LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} resolve src{} edram 0x{:X} fmt {} surface {} pitch {} msaa {} -> 0x{:08X} copy {} clear color {} depth {} downsample {} rect ({},{})-({},{}) winoff {:08X} destpitch {:08X} destinfo {:08X} texture {}x{} surface {}x{} depthclear {:08X} colorclear {:08X}",
                g_frameIndex, g_draws.load(),
                source, fromDepth ? (Reg(RB_DEPTH_INFO) & 0xFFF) : (Reg(RB_COLOR_INFO) & 0xFFF), fromDepth ? 0u : ((Reg(RB_COLOR_INFO) >> 16) & 0xF),
                static_cast<const void*>(surface), Reg(RB_SURFACE_INFO) & 0x3FFF, (Reg(RB_SURFACE_INFO) >> 16) & 3, destBase, copy,
                args.clearColor, args.clearDepth, args.downsampleSource != nullptr, args.rect.left, args.rect.top, args.rect.right, args.rect.bottom,
                Reg(PA_SC_WINDOW_OFFSET), Reg(RB_COPY_DEST_PITCH), Reg(RB_COPY_DEST_INFO), textureWidth, textureHeight, surface->width, surface->height, Reg(RB_DEPTH_CLEAR), Reg(RB_COLOR_CLEAR));
        if (args.clearColor)
            NoteSurfaceWrite(surface);
        if (args.clearDepth)
            NoteSurfaceWrite(args.depth);

        RenderCommand cmd;
        cmd.type = RenderCommandType::XenosResolve;
        cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
        g_renderQueue.enqueue(cmd);

        if (copy && args.texture != nullptr)
        {
            uint32_t regionBpp = 4;
            switch ((Reg(RB_COPY_DEST_INFO) >> 7) & 0x3F)
            {
            case 26: case 32: case 37: regionBpp = 8; break;
            case 38: regionBpp = 16; break;
            case 2: regionBpp = 1; break;
            case 10: case 24: case 30: regionBpp = 2; break;
            }
            auto& region = g_resolveRegions[destBase];
            const bool sameTexture = region.texture == args.texture;
            region.texture = args.texture;
            region.width = std::min<uint32_t>(std::max<int32_t>(sameTexture ? int32_t(region.width) : 0, args.rect.right), args.texture->width);
            region.height = std::min<uint32_t>(std::max<int32_t>(sameTexture ? int32_t(region.height) : 0, args.rect.bottom), args.texture->height);
            region.destPitch = Reg(RB_COPY_DEST_PITCH) & 0x3FFF;
            region.bytesPerPixel = regionBpp;
            region.depthUnorm = fromDepth && ((Reg(RB_DEPTH_INFO) >> 16) & 1) == 0;
            ++region.generation;
        }
        if (copy)
        {
            ++g_resolveGenerations[destBase];
            g_resolveSources[destBase] = surface;
            g_resolveByAddress[destBase] = args.texture;
            if (auto carried = g_carriedResolves.find(destBase); carried != g_carriedResolves.end())
            {
                for (GuestTexture*& bound : g_boundTextures)
                    if (bound == carried->second)
                        bound = reinterpret_cast<GuestTexture*>(uintptr_t(1));
                DestructResource(carried->second);
                g_carriedResolves.erase(carried);
            }
            ++g_resolveEpoch;
            std::lock_guard lock(g_debugSurfacesMutex);
            g_debugSurfaces[destBase & 0x1FFFF000] = surface;
            g_debugTextures[destBase & 0x1FFFF000] = args.texture;
        }
    }

    static uint16_t SwapIndex16(uint16_t value, uint32_t endian)
    {
        return endian == 1 ? ByteSwap(value) : value; // 8in16
    }

    // ---------------------------------------------------------------------------------------
    // EDRAM aliasing: EDRAM is untyped, and GTA IV restores scene depth after the G-buffer
    // resolve by drawing the depth bits as k_8_8_8_8 color into the depth buffer's EDRAM. Host
    // surfaces are separate textures, so the order of writes is tracked, and a depth buffer whose
    // EDRAM was last written as 8888 color is converted from that color when it is used again.
    // ---------------------------------------------------------------------------------------

    // Call before the current depth buffer is read (depth or stencil test).
    static void ResolveDepthAliasing()
    {
        static const bool s_disabled = Debug::Get("XENOS_NO_EDRAM_ALIASING") != nullptr;
        const uint32_t pitch = Reg(RB_SURFACE_INFO) & 0x3FFF;
        const uint32_t depthInfo = Reg(RB_DEPTH_INFO);
        if (pitch == 0 || s_disabled)
            return;
        const uint64_t colorKey = (uint64_t(depthInfo & 0xFFF) << 32) | pitch; // format group 0 (8888)
        auto it = g_surfaces.find(colorKey);
        if (it == g_surfaces.end() || it->second == nullptr)
            return;
        GuestSurface* color = it->second;
        GuestSurface* depth = GetDepthSurface();
        // RELIBERTY_XENOS_ALIAS_LOG: the first main-scene depth use of each frame: whether the
        // frame's depth is restored from its resolve texture or converted from the 8888 colour the
        // game drew over the EDRAM.
        static const bool s_aliasLog = Debug::Get("XENOS_ALIAS_LOG") != nullptr;
        if (s_aliasLog && pitch >= 1000 && LastSurfaceWrite(color) > LastSurfaceWrite(depth))
        {
            static uint32_t s_aliasFrame = UINT32_MAX;
            if (s_aliasFrame != g_frameIndex)
            {
                s_aliasFrame = g_frameIndex;
                const bool hasRestore = g_pendingDepthRestores.count(color) != 0;
                const char* action = hasRestore ? "restore" : (((depthInfo >> 16) & 1) ? "color2depth" : "unimplemented");
                LOGF_IMPL(Utility, "Xenos", "alias f{} edram 0x{:X} pitch {} color {} depth {} pending {} depthmode {} action {}", g_frameIndex,
                    depthInfo & 0xFFF, pitch, LastSurfaceWrite(color), LastSurfaceWrite(depth), g_pendingDepthRestores.count(color), (depthInfo >> 16) & 1, action);
            }
        }
        if (TraceFrame())
            LOGF_IMPL(Utility, "Xenos", "trace f{} depth use edram 0x{:X} pitch {}: color write {} depth write {} pending restore {}", g_frameIndex,
                depthInfo & 0xFFF, pitch, LastSurfaceWrite(color), LastSurfaceWrite(depth), g_pendingDepthRestores.count(color));
        if (depth == nullptr || LastSurfaceWrite(color) <= LastSurfaceWrite(depth))
            return;

        NoteSurfaceWrite(depth);
        if (auto restore = g_pendingDepthRestores.find(color); restore != g_pendingDepthRestores.end())
        {
            if (++g_depthRestores <= 4)
                LOGF_IMPL(Utility, "Xenos", "EDRAM aliasing: depth edram=0x{:X} pitch {} restored from its resolve texture", depthInfo & 0xFFF, pitch);
            RestoreDepthArgs args{ restore->second, depth };
            g_taaMaterials[depth] = restore->second;
            g_pendingDepthRestores.erase(restore);
            RenderCommand cmd;
            cmd.type = RenderCommandType::XenosRestoreDepth;
            cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
            g_renderQueue.enqueue(cmd);
            return;
        }
        if (((depthInfo >> 16) & 1) == 0)
        {
            static bool s_logged = false;
            if (!s_logged)
                LOGF_IMPL(Utility, "Xenos", "EDRAM color->depth aliasing with {} depth is not implemented", "D24S8 (unorm)");
            s_logged = true;
            return;
        }

        if (++g_colorToDepthConversions <= 4)
            LOGF_IMPL(Utility, "Xenos", "EDRAM aliasing: depth edram=0x{:X} pitch {} restored from 8888 color", depthInfo & 0xFFF, pitch);
        ColorToDepthArgs args{ color, depth };
        RenderCommand cmd;
        cmd.type = RenderCommandType::XenosColorToDepth;
        cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
        g_renderQueue.enqueue(cmd);

        // The restore draw replaced the depth binding on the render thread.
        g_boundDepth = reinterpret_cast<GuestSurface*>(1);
    }

    static void ProcRestoreDepth(const RenderCommand& cmd)
    {
        const auto& args = *reinterpret_cast<const RestoreDepthArgs*>(cmd.xenos.args);
        if (PopulateBarriersForStretchRect(nullptr, args.depth))
        {
            FlushBarriers();
            ExecutePendingStretchRectCommands(nullptr, args.depth);
        }
        AddBarrier(args.texture, RenderTextureLayout::COPY_SOURCE);
        AddBarrier(args.depth, RenderTextureLayout::COPY_DEST);
        FlushBarriers();
        RenderBox box;
        box.left = 0;
        box.top = 0;
        box.right = std::min(ScaledSize(args.texture->width, args.texture->scale), ScaledSize(args.depth->width, args.depth->scale));
        box.bottom = std::min(ScaledSize(args.texture->height, args.texture->scale), ScaledSize(args.depth->height, args.depth->scale));
        box.front = 0;
        box.back = 1;
        auto& commandList = g_commandLists[g_frame];
        commandList->copyTextureRegion(RenderTextureCopyLocation::Subresource(args.depth->texture, 0),
            RenderTextureCopyLocation::Subresource(args.texture->texture, 0), 0, 0, 0, &box);
        AddBarrier(args.texture, RenderTextureLayout::SHADER_READ);
        FlushBarriers();

        // The stencil the game's restore pass leaves (deferred_lighting/53, drawn in EDRAM depth
        // mode: its color output becomes the raw depth/stencil word) is not the G-buffer's: the
        // depth bytes are copied, and the stencil byte is 0xFF where there is depth (geometry) and
        // 0x80 where the depth is 0 (sky). The lighting passes rely on it: the sun pass tests
        // "stencil & 1", light volumes start from 0xFF. Clear to 0x80, then 0xFF where depth != 0.
        static const bool s_keepStencil = Debug::Get("XENOS_RESTORE_KEEP_STENCIL") != nullptr;
        if (s_keepStencil)
            return;
        static std::unique_ptr<RenderPipeline> s_stencilPipeline;
        if (s_stencilPipeline == nullptr)
        {
            RenderGraphicsPipelineDesc desc;
            desc.pipelineLayout = g_pipelineLayout.get();
            desc.vertexShader = g_copyShader.get(); // full-screen triangle at z = 0
            desc.pixelShader = nullptr;
            desc.depthTargetFormat = RenderFormat::D32_FLOAT_S8_UINT;
            desc.depthEnabled = true;
            desc.depthWriteEnabled = false;
            desc.depthFunction = RenderComparisonFunction::NOT_EQUAL;
            desc.stencilEnabled = true;
            desc.stencilReadMask = 0xFF;
            desc.stencilWriteMask = 0xFF;
            desc.stencilReference = 0xFF;
            desc.stencilFrontFace.passOp = desc.stencilBackFace.passOp = RenderStencilOp::REPLACE;
            desc.stencilFrontFace.compareFunction = desc.stencilBackFace.compareFunction = RenderComparisonFunction::ALWAYS;
            s_stencilPipeline = ::g_device->createGraphicsPipeline(desc);
        }
        AddBarrier(args.depth, RenderTextureLayout::DEPTH_WRITE);
        FlushBarriers();
        SetFramebuffer(nullptr, args.depth, true);
        const RenderRect rect(0, 0, box.right, box.bottom);
        commandList->clearDepthStencil(false, true, 0.0f, 0x80, &rect, 1);
        commandList->setViewports(RenderViewport(0.0f, 0.0f, float(ScaledSize(args.depth->width, args.depth->scale)), float(ScaledSize(args.depth->height, args.depth->scale)), 0.0f, 1.0f));
        commandList->setScissors(rect);
        commandList->setPipeline(s_stencilPipeline.get());
        commandList->drawInstanced(3, 1, 0, 0);

        g_dirtyStates.renderTargetAndDepthStencil = true;
        g_dirtyStates.viewport = true;
        g_dirtyStates.pipelineState = true;
        g_dirtyStates.scissorRect = true;
        g_dirtyStates.depthBias = true;
    }

    static void ProcColorToDepth(const RenderCommand& cmd)
    {
        const auto& args = *reinterpret_cast<const ColorToDepthArgs*>(cmd.xenos.args);
        auto& commandList = g_commandLists[g_frame];

        static std::unique_ptr<RenderShader> s_depthShader, s_stencilShader;
        static std::unique_ptr<RenderPipeline> s_depthPipeline, s_stencilPipelines[8];
        if (s_depthPipeline == nullptr)
        {
            s_depthShader = ::g_device->createShader(g_xenos_color_to_depth_ps_spirv, sizeof(g_xenos_color_to_depth_ps_spirv), "shaderMain", RenderShaderFormat::SPIRV);
            s_stencilShader = ::g_device->createShader(g_xenos_color_to_stencil_ps_spirv, sizeof(g_xenos_color_to_stencil_ps_spirv), "shaderMain", RenderShaderFormat::SPIRV);

            RenderGraphicsPipelineDesc desc;
            desc.pipelineLayout = g_pipelineLayout.get();
            desc.vertexShader = g_copyShader.get();
            desc.pixelShader = s_depthShader.get();
            desc.depthTargetFormat = RenderFormat::D32_FLOAT_S8_UINT;
            desc.depthEnabled = true;
            desc.depthWriteEnabled = true;
            desc.depthFunction = RenderComparisonFunction::ALWAYS;
            desc.stencilEnabled = true;
            desc.stencilWriteMask = 0xFF;
            desc.stencilReference = 0;
            desc.stencilFrontFace.passOp = desc.stencilBackFace.passOp = RenderStencilOp::REPLACE;
            desc.stencilFrontFace.compareFunction = desc.stencilBackFace.compareFunction = RenderComparisonFunction::ALWAYS;
            s_depthPipeline = ::g_device->createGraphicsPipeline(desc);

            desc.pixelShader = s_stencilShader.get();
            desc.depthEnabled = false;
            desc.depthWriteEnabled = false;
            desc.stencilReference = 0xFF;
            for (uint32_t bit = 0; bit < 8; bit++)
            {
                desc.stencilWriteMask = 1u << bit;
                s_stencilPipelines[bit] = ::g_device->createGraphicsPipeline(desc);
            }
        }

        if (PopulateBarriersForStretchRect(args.color, args.depth))
        {
            FlushBarriers();
            ExecutePendingStretchRectCommands(args.color, args.depth);
        }
        AddBarrier(args.color, RenderTextureLayout::SHADER_READ);
        AddBarrier(args.depth, RenderTextureLayout::DEPTH_WRITE);
        FlushBarriers();

        SetFramebuffer(nullptr, args.depth, true);
        commandList->setViewports(RenderViewport(0.0f, 0.0f, float(ScaledSize(args.depth->width, args.depth->scale)), float(ScaledSize(args.depth->height, args.depth->scale)), 0.0f, 1.0f));
        commandList->setScissors(RenderRect(0, 0, std::min(ScaledSize(args.depth->width, args.depth->scale), ScaledSize(args.color->width, args.color->scale)),
            std::min(ScaledSize(args.depth->height, args.depth->scale), ScaledSize(args.color->height, args.color->scale))));

        uint32_t pushConstant = args.color->descriptorIndex;
        commandList->setPipeline(s_depthPipeline.get());
        commandList->setGraphicsPushConstants(0, &pushConstant, 0, sizeof(uint32_t));
        commandList->drawInstanced(6, 1, 0, 0);
        for (uint32_t bit = 0; bit < 8; bit++)
        {
            pushConstant = args.color->descriptorIndex | (bit << 24);
            commandList->setPipeline(s_stencilPipelines[bit].get());
            commandList->setGraphicsPushConstants(0, &pushConstant, 0, sizeof(uint32_t));
            commandList->drawInstanced(6, 1, 0, 0);
        }

        g_dirtyStates.renderTargetAndDepthStencil = true;
        g_dirtyStates.viewport = true;
        g_dirtyStates.pipelineState = true;
        g_dirtyStates.scissorRect = true;
        g_dirtyStates.vertexShaderConstants = true; // the push constants invalidate them (Vulkan)
        g_dirtyStates.depthBias = true;
    }

    // Tone-mapping compensation, default 1 (it was 2 while the RB_COLOR_INFO exponent bias was
    // missing and the light buffer came out twice as bright).
    // Tone-mapping compensation (Config::ExposureScale; dev builds: RELIBERTY_XENOS_EXPOSURE_SCALE
    // or the live file exposure_scale override it). Updated at each swap.
    static float g_exposureScale = 1.0f;
    // Edge anti-aliasing on (Config::EdgeAntiAliasing; dev builds: the live file edge_aa, 0 or 1,
    // overrides it for A/B shots). Updated at each swap.
    static bool g_edgeAntiAliasing = true;
    // Foliage (gta_trees) is alpha tested and writes depth, so the GPU can only test depth after
    // the pixel shader ran: every leaf card in a canopy runs the full shader (five filtered taps
    // into three targets) whether a nearer leaf covers it or not. At 4K the trees were the most
    // expensive draws in the frame (2.5-3.4 ms at the park bookmarks). Such a draw is drawn twice:
    // depth and stencil only (the colour-only taps drop out of that pipeline), then colour with
    // depth and stencil writes off, so hidden pixels are rejected before the shader. The colour
    // draw keeps the alpha test (fragments the first draw discarded stay discarded), tests with
    // the comparison widened to equal and a small bias towards the camera (the second draw's
    // depth need not match the first's to the last bit). Dev builds: live file foliage_prepass
    // (0 = off).
    static bool g_foliagePrepass = true;
    // Sun shadow filtering (Config::ShadowFiltering; dev builds: the live file shadow_filter, 0 or 1,
    // and shadow_bias, the PCF depth bias, override it). Updated at each swap.
    static bool g_shadowFiltering = true;
    static float g_shadowBias = 0.0f;
    static bool g_shadowRotate = true; // dev: live file shadow_rotate, 0 leaves the kernel as the game has it
    // The angle the sun shadow kernel is turned by in this draw, on top of the game's own (shadowRotate
    // in shader_common.h). The game's depends on the pixel only and alternates between two nearly opposite
    // ones from column to column: shadow edges showed it as a comb, which temporal AA kept, because
    // the jitter moves the scene and not the pattern. One angle for each of the jitter's phases averages it
    // out, and repeats with them, which the test for what only repeats (xenos_taa_ps) needs. Odd phases are
    // half a turn from even ones: those follow each other, so that two frames already cancel the
    // comb where the history is short (moving cars, people). Only what is accumulated: the draws into
    // the scene before its composite.
    static float ShadowRotation()
    {
        if (!g_shadowRotate || !g_temporalAA || g_taaLastFrame + 1 != g_frameIndex)
            return 0.0f;
        // Looked up, not GetDepthSurface: that one creates a surface, and not every draw here binds one.
        const auto depth = g_surfaces.find(DepthSurfaceKey());
        if (depth == g_surfaces.end() || depth->second != g_taaSceneDepth)
            return 0.0f;
        const uint32_t phase = TaaPhase();
        return std::numbers::pi_v<float> * (float(phase & 1) + 0.25f * float(phase >> 1));
    }

    // Sun shadow caster bookkeeping for the frame (batches start at the stencil marking draws of
    // the sector passes) and the debug skip read from <debug dir>/skip_casters (swap handler):
    //   b<first>[-<last>]  skip the caster draws of those batches (1-4)
    //   c<first>-<last>    skip caster draws by index, counted from the frame's first caster
    //   s                  skip the skinned casters (vertex shader shadowzdir/1: cars, peds)
    struct CasterState { uint32_t batch = 0, casters = 0; bool inMarking = false; };
    struct CasterSkip { bool active = false, byBatch = false, skinnedOnly = false; uint32_t first = 0, last = 0; };
    static CasterState g_casterState;
    static CasterSkip g_casterSkip;
    // Debug: skip every draw whose "vs|ps" shader names contain one of the comma separated
    // substrings in <debug dir>/skip_shader (re-read every 15 frames), e.g. "vehglass/1|,interior2".
    static std::vector<std::string> g_skipShaders;
    // Debug: global memory barrier before draws matching <debug dir>/barrier_shader (same syntax,
    // "*" = every draw), to find draws that read GPU writes without a barrier.
    static std::vector<std::string> g_barrierShaders;
    static bool MatchesShaderPatterns(const std::vector<std::string>& patterns, const std::string& names)
    {
        for (const auto& pattern : patterns)
            if (pattern == "*" || names.find(pattern) != std::string::npos)
                return true;
        return false;
    }
    // Old behaviour for A/B tests: clamp blended 7e3 colors before blending
    // (RELIBERTY_XENOS_CLAMP_BLEND_SOURCE=1, or while <debug dir>/clamp_blend exists).
    static bool g_clampBlendSource = Debug::Get("XENOS_CLAMP_BLEND_SOURCE") != nullptr;
    static bool TraceFrame()
    {
        if (g_traceThisFrame)
            return true;
        static const auto ranges = [] {
            std::vector<std::pair<uint32_t, uint32_t>> result;
            if (const char* value = Debug::Get("XENOS_TRACE_FRAMES"))
            {
                uint32_t first, last;
                int consumed;
                while (sscanf(value, "%u-%u%n", &first, &last, &consumed) == 2)
                {
                    result.emplace_back(first, last);
                    value += consumed;
                    if (*value != ',')
                        break;
                    ++value;
                }
            }
            return result;
        }();
        for (auto& [first, last] : ranges)
        {
            if (g_frameIndex >= first && g_frameIndex <= last)
                return true;
        }
        return false;
    }

    // Window offset used by draws of each predicated tile (bin select), learned from the draws.
    static std::unordered_map<uint64_t, std::pair<int32_t, int32_t>> g_tileOffsets;

    static bool IsClearDraw(const GpuCP::DrawInfo& info)
    {
        if (info.vertexShaderImmediate == nullptr || info.vertexShaderImmediateSize != std::size(kClearVertexShader))
            return false;
        for (size_t i = 0; i < std::size(kClearVertexShader); i++)
        {
            if (ByteSwap(info.vertexShaderImmediate[i]) != kClearVertexShader[i])
                return false;
        }
        return true;
    }

    // Clears made through a 4x MSAA view, applied to the host surface twice as wide (the "twin",
    // see EmulateClear). A 4x view row is a row of a 2x MSAA twin (the G-buffer: samples stacked
    // vertically), but two rows of a 1x twin (2x2 samples per pixel): the shadow map (1280x1280,
    // cleared through a 640x640 view) and the main depth buffer under the phone (bottom right
    // quarter cleared through a 4x view). The main depth buffer is drawn both as 2x (G-buffer) and
    // 1x (overlays), so the rows are decided when the twin is next bound for drawing, with that
    // draw's mode. Before a resolve or a swap, pending clears use the old rule: only clears reaching
    // below the screen (the square shadow map) double. RELIBERTY_XENOS_TWIN_CLEAR_ROWS=0: never.
    // A twin that does not exist yet at the clear is looked up again when the clear is flushed: after
    // a resolution switch every surface is created again at its first use, and the shadow map's
    // clear comes before the first draw on it. Without the twin the clear did not start the sun
    // shadow pass, its resolves read the scene surface and left the map's resolve textures at the
    // scene's scale; the stand-ins were then resolved into them (misplaced shadows until the next
    // switch).
    struct PendingTwinClear
    {
        ClearArgs args{};
        uint64_t missing[5] = {}; // surface keys of twins not created yet: depth, colour 0-3
        std::vector<std::pair<int32_t, int32_t>> offsets;
        bool fallbackDouble = false;
        uint32_t frame = 0;
    };
    static std::vector<PendingTwinClear> g_pendingTwinClears;

    // msaa < 0: flush everything with the fallback rule; otherwise flush the clears touching one
    // of the given surfaces, which are about to be drawn with that MSAA mode.
    static void FlushTwinClears(int32_t msaa, GuestSurface* a, GuestSurface* b)
    {
        if (g_pendingTwinClears.empty())
            return;
        static const bool s_twinRows = [] { const char* v = Debug::Get("XENOS_TWIN_CLEAR_ROWS"); return v == nullptr || strcmp(v, "0") != 0; }();
        for (size_t i = 0; i < g_pendingTwinClears.size();)
        {
            PendingTwinClear& pending = g_pendingTwinClears[i];
            for (uint32_t k = 0; k < 5; k++)
            {
                if (pending.missing[k] == 0)
                    continue;
                auto it = g_surfaces.find(pending.missing[k]);
                if (it == g_surfaces.end() || it->second == nullptr)
                    continue;
                (k == 0 ? pending.args.depth : pending.args.color[k - 1]) = it->second;
                pending.missing[k] = 0;
                NoteSurfaceWrite(it->second);
            }
            bool touches = msaa < 0;
            const auto matches = [&](GuestSurface* surface) { return surface != nullptr && (surface == a || surface == b); };
            touches |= matches(pending.args.depth);
            for (GuestSurface* color : pending.args.color)
                touches |= matches(color);
            if (!touches)
            {
                ++i;
                continue;
            }
            const auto& color = pending.args.color;
            if (pending.args.depth == nullptr && color[0] == nullptr && color[1] == nullptr && color[2] == nullptr && color[3] == nullptr)
            {
                g_pendingTwinClears.erase(g_pendingTwinClears.begin() + i); // no twin was ever created
                continue;
            }
            int32_t twinMsaa = msaa;
            if (twinMsaa < 0)
            {
                for (GuestSurface* surface : { pending.args.depth, pending.args.color[0], pending.args.color[1], pending.args.color[2], pending.args.color[3] })
                    if (auto it = g_surfaceDrawMsaa.find(surface); surface != nullptr && it != g_surfaceDrawMsaa.end())
                        twinMsaa = it->second;
            }
            const bool doubleRows = s_twinRows && (twinMsaa < 0 ? pending.fallbackDouble : twinMsaa == 0);
            ClearArgs twin = pending.args;
            if (doubleRows)
            {
                twin.rect.top *= 2;
                twin.rect.bottom *= 2;
            }
            // The square shadow depth is cleared through this twin (the sun shadow pass starts).
            twin.depth = SunShadowClear(twin.depth, twin.rect);
            if (TraceFrame())
                LOGF_IMPL(Utility, "Xenos", "trace f{} twin clear ({},{})-({},{}) depth {} msaa {} (from frame {})", g_frameIndex, twin.rect.left, twin.rect.top,
                    twin.rect.right, twin.rect.bottom, twin.depth != nullptr, msaa, pending.frame);
            for (auto [offsetX, offsetY] : pending.offsets)
            {
                ClearArgs moved = twin;
                moved.rect.left -= offsetX;
                moved.rect.right -= offsetX;
                moved.rect.top -= offsetY;
                moved.rect.bottom -= offsetY;
                RenderCommand twinCmd;
                twinCmd.type = RenderCommandType::XenosClear;
                twinCmd.xenos.args = g_intermediaryUploadAllocator.allocate(&moved, sizeof(moved));
                g_renderQueue.enqueue(twinCmd);
            }
            g_pendingTwinClears.erase(g_pendingTwinClears.begin() + i);
        }
    }

    static void EmulateClear(bool depthOnly)
    {
        const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH), fetch1 = Reg(SHADER_CONSTANT_FETCH + 1);
        if ((fetch0 & 3) != 3) // not a vertex fetch constant
            return;
        float v[21];
        memcpy(v, g_memory.base + GpuCP::GpuToGuest(fetch0 & 0x1FFFFFFC), sizeof(v));
        EndianSwap(reinterpret_cast<uint8_t*>(v), sizeof(v), fetch1 & 3);

        float minX = v[0], maxX = v[0], minY = v[1], maxY = v[1];
        for (uint32_t i = 1; i < 3; i++)
        {
            minX = std::min(minX, v[i * 7]);
            maxX = std::max(maxX, v[i * 7]);
            minY = std::min(minY, v[i * 7 + 1]);
            maxY = std::max(maxY, v[i * 7 + 1]);
        }
        // The rect list's fourth corner (v1 + v2 - v0) lies inside the bounding box of the three.
        const uint32_t tl = Reg(PA_SC_WINDOW_SCISSOR_TL), br = Reg(PA_SC_WINDOW_SCISSOR_BR);
        ClearArgs args{};
        args.rect = RenderRect(
            std::max<int32_t>(int32_t(std::lround(minX)), int32_t(tl & 0x7FFF)),
            std::max<int32_t>(int32_t(std::lround(minY)), int32_t((tl >> 16) & 0x7FFF)),
            std::min<int32_t>(int32_t(std::lround(maxX)), int32_t(br & 0x7FFF)),
            std::min<int32_t>(int32_t(std::lround(maxY)), int32_t((br >> 16) & 0x7FFF)));
        if (args.rect.right <= args.rect.left || args.rect.bottom <= args.rect.top)
            return;

        const uint32_t depthControl = Reg(RB_DEPTHCONTROL);
        args.clearDepth = (depthControl & 6) == 6 && ((depthControl >> 4) & 7) == 7;
        args.clearStencil = (depthControl & 1) && ((depthControl >> 8) & 7) == 7 && ((depthControl >> 14) & 7) == 2;
        args.z = std::clamp(v[2], 0.0f, 1.0f);
        args.stencil = Reg(RB_STENCILREFMASK) & 0xFF;
        if (args.clearDepth || args.clearStencil)
            args.depth = GetDepthSurface();

        const uint32_t colorMask = depthOnly ? 0 : Reg(RB_COLOR_MASK);
        for (uint32_t i = 0; i < 4; i++)
        {
            if (((colorMask >> (4 * i)) & 0xF) == 0)
            {
                if (i > 0)
                    break;
                continue;
            }
            args.color[i] = GetColorSurface(i);
        }
        memcpy(args.colorValue, v + 3, sizeof(args.colorValue));

        if (args.depth == nullptr && args.color[0] == nullptr && args.color[1] == nullptr)
            return;
        if (args.color[0] == nullptr)
            args.depth = SunShadowClear(args.depth, args.rect);

        if (TraceFrame())
            LOGF_IMPL(Utility, "Xenos", "trace f{} clear rect ({},{})-({},{}) depth {} {} stencil {} 0x{:X} (refmask 0x{:08X} bf 0x{:08X} depthctl 0x{:08X}) color mask 0x{:X} depth edram 0x{:X} pitch {} msaa {}", g_frameIndex,
                args.rect.left, args.rect.top, args.rect.right, args.rect.bottom, args.clearDepth, args.z, args.clearStencil, args.stencil,
                Reg(RB_STENCILREFMASK), Reg(RB_STENCILREFMASK_BF), depthControl, colorMask,
                Reg(RB_DEPTH_INFO) & 0xFFF, Reg(RB_SURFACE_INFO) & 0x3FFF, (Reg(RB_SURFACE_INFO) >> 16) & 3);
        if (args.depth != nullptr && !(args.clearDepth && args.clearStencil))
            ResolveDepthAliasing(); // partial clear: the rest of the depth buffer must be current
        NoteSurfaceWrite(args.depth);
        for (GuestSurface* color : args.color)
            NoteSurfaceWrite(color);

        ++g_emulatedClears;
        if (g_debug && g_emulatedClears <= 20)
            LOGF_IMPL(Utility, "Xenos", "clear rect ({},{})-({},{}) depth {} {} stencil {} {} color mask 0x{:X} ({} {} {} {})",
                args.rect.left, args.rect.top, args.rect.right, args.rect.bottom, args.clearDepth, args.z, args.clearStencil, args.stencil,
                colorMask, args.colorValue[0], args.colorValue[1], args.colorValue[2], args.colorValue[3]);

        RenderCommand cmd;
        cmd.type = RenderCommandType::XenosClear;
        cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
        g_renderQueue.enqueue(cmd);

        // A 4x MSAA view (2x2 samples per pixel) of EDRAM covers the same memory as a surface twice
        // as wide (GTA IV clears its 2x MSAA 1280-wide G-buffer tiles through a 640-wide 4x view).
        // Host surfaces are keyed by pitch, so clear that surface too.
        const uint32_t pitch = Reg(RB_SURFACE_INFO) & 0x3FFF;
        if (((Reg(RB_SURFACE_INFO) >> 16) & 3) == 2)
        {
            ClearArgs twin = args;
            twin.rect.left *= 2;
            twin.rect.right *= 2;
            twin.depth = nullptr;
            PendingTwinClear pending;
            // A twin not created yet is looked up again when the clear is flushed (PendingTwinClear).
            const auto findTwin = [&](uint64_t key, uint32_t slot) -> GuestSurface*
            {
                auto it = g_surfaces.find(key);
                if (it != g_surfaces.end() && it->second != nullptr)
                    return it->second;
                pending.missing[slot] = key;
                return nullptr;
            };
            if (args.depth != nullptr)
                twin.depth = findTwin((1ull << 63) | (uint64_t(Reg(RB_DEPTH_INFO) & 0xFFF) << 32) | (pitch * 2), 0);
            bool any = args.depth != nullptr;
            for (uint32_t i = 0; i < 4; i++)
            {
                twin.color[i] = nullptr;
                if (args.color[i] == nullptr)
                    continue;
                twin.color[i] = findTwin(ColorSurfaceKey(i, pitch * 2), 1 + i);
                any = true;
            }
            // The clear runs in EDRAM tile space (no window offset), while the wide surface is drawn
            // per predicated tile at its screen position. Move the clear by the window offset that
            // draws of this tile (bin select) use; a clear outside predication covers every tile.
            // Rows depend on how the twin is drawn next (see FlushTwinClears), so the clear waits.
            if (any)
            {
                pending.args = twin;
                const uint64_t binSelect = GpuCP::GetBinSelect();
                if (binSelect == ~0ull || g_tileWiden)
                {
                    pending.offsets.emplace_back(0, 0);
                    for (auto& [bin, offset] : g_tileOffsets)
                    {
                        if (std::find(pending.offsets.begin(), pending.offsets.end(), offset) == pending.offsets.end())
                            pending.offsets.push_back(offset);
                    }
                }
                else if (auto it = g_tileOffsets.find(binSelect); it != g_tileOffsets.end())
                {
                    pending.offsets.push_back(it->second);
                }
                pending.fallbackDouble = args.rect.bottom * 2 > 720;
                pending.frame = g_frameIndex;
                NoteSurfaceWrite(twin.depth);
                for (GuestSurface* color : twin.color)
                    NoteSurfaceWrite(color);
                if (!pending.offsets.empty())
                    g_pendingTwinClears.push_back(std::move(pending));
            }
        }
    }

    // Fetch constants (sampler registers) a pixel shader declares in its constant table, as a
    // bit mask; all 16 when the table lists none (GTA IV has shaders that fetch from samplers
    // without a table entry). Layouts: XenosRecomp shader.h / constant_table.h (big endian).
    static uint32_t PixelShaderSamplerMask(const uint8_t* container)
    {
        if (container == nullptr)
            return 0xFFFF;
        static std::unordered_map<const uint8_t*, uint32_t> s_masks;
        auto [it, inserted] = s_masks.try_emplace(container, 0xFFFF);
        if (!inserted)
            return it->second;
        auto be32 = [](const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return ByteSwap(v); };
        auto be16 = [](const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return ByteSwap(v); };
        const uint8_t* table = container + be32(container + 16) + 4; // ConstantTableContainer::constantTable
        const uint32_t constants = be32(table + 12), infoOffset = be32(table + 16);
        uint32_t mask = 0;
        for (uint32_t i = 0; i < constants && i < 256; i++)
        {
            const uint8_t* info = table + infoOffset + i * 20; // ConstantInfo
            if (be16(info + 4) != 3) // RegisterSet::Sampler
                continue;
            const uint32_t first = be16(info + 6), count = std::max<uint32_t>(be16(info + 8), 1);
            for (uint32_t r = first; r < first + count && r < 16; r++)
                mask |= 1u << r;
        }
        it->second = mask != 0 ? mask : 0xFFFF;
        return it->second;
    }

    // Whether a fetch constant the pixel shader declares points at a resolve (render target
    // contents), not a texture the game loaded.
    static bool PixelShaderSamplesResolve(const uint8_t* container)
    {
        const uint32_t samplerMask = PixelShaderSamplerMask(container);
        for (uint32_t slot = 0; slot < 16; slot++)
        {
            if ((samplerMask & (1u << slot)) == 0)
                continue;
            const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH + slot * 6), fetch1 = Reg(SHADER_CONSTANT_FETCH + slot * 6 + 1);
            if ((fetch0 & 3) == 2 && g_resolveByAddress.count(fetch1 & 0x1FFFF000) != 0)
                return true;
        }
        return false;
    }

    // Whether a draw is a reduction pass: a fetch constant the pixel shader declares points at a
    // guest-resolution downsample or reduction resolve no smaller than the draw's viewport. The
    // post-processing downsamples, blurs and luminance steps are; the composite, which magnifies
    // the 320x180 bloom onto the scene, is not.
    static bool IsReductionPass(const uint8_t* container, const RenderViewport& viewport)
    {
        if (g_reductionTextures.empty() || viewport.width <= 0.0f || viewport.height <= 0.0f)
            return false;
        const uint32_t samplerMask = PixelShaderSamplerMask(container);
        for (uint32_t slot = 0; slot < 16; slot++)
        {
            if ((samplerMask & (1u << slot)) == 0)
                continue;
            const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH + slot * 6), fetch1 = Reg(SHADER_CONSTANT_FETCH + slot * 6 + 1),
                fetch2 = Reg(SHADER_CONSTANT_FETCH + slot * 6 + 2);
            if ((fetch0 & 3) != 2)
                continue;
            auto it = g_resolveByAddress.find(fetch1 & 0x1FFFF000);
            if (it == g_resolveByAddress.end() || g_reductionTextures.count(it->second) == 0)
                continue;
            const float width = float((fetch2 & 0x1FFF) + 1), height = float(((fetch2 >> 13) & 0x1FFF) + 1);
            if (viewport.width <= width && viewport.height <= height)
                return true;
        }
        return false;
    }

    static bool DrawWatchRange(uint32_t address, uint32_t size)
    {
        for (uint32_t a : g_drawWatch.addresses)
            if (a >= address && a - address < size)
                return true;
        return false;
    }

    struct DrawWatchScope
    {
        const bool active = g_drawWatchActive;
        bool match = false;
        DrawDrop drop = DrawDrop::Drawn;
        DrawSignature signature;

        DrawWatchScope(const GpuCP::DrawInfo& info, const uint8_t* psContainer)
        {
            if (!active)
                return;
            signature.vs = info.vertexShaderAddress;
            signature.ps = info.pixelShaderAddress;
            static const bool s_streamTrace = Debug::Get("STREAM_TRACE") != nullptr;
            if (s_streamTrace && g_drawWatch.diff && info.indexAddress != 0)
            {
                const auto* alu = reinterpret_cast<const uint32_t*>(g_memory.base + 0x7FC80000 + SHADER_CONSTANT_ALU * 4);
                auto vsc = [alu](uint32_t reg, uint32_t lane) { return std::bit_cast<float>(ByteSwap(alu[reg * 4 + lane])); };
                const float tx = vsc(3, 0), ty = vsc(3, 1), tz = vsc(3, 2);
                const float dx = tx - g_streamTraceCamera[0], dy = ty - g_streamTraceCamera[1], dz = tz - g_streamTraceCamera[2];
                if (tx != 0.0f || ty != 0.0f || tz != 0.0f) // (identity: geometry in world space, position unknown)
                    signature.distance = std::sqrt(dx * dx + dy * dy + dz * dz);
                signature.fade = vsc(256 + 39, 0); // the pixel shader's bank
                signature.colorControl = Reg(RB_COLORCONTROL);
            }
            signature.index = info.indexAddress;
            signature.count = info.count;
            if (info.indexAddress != 0)
                match |= DrawWatchRange(info.indexAddress, info.count * (info.index32 ? 4u : 2u));
            const uint32_t samplerMask = psContainer != nullptr ? PixelShaderSamplerMask(psContainer) : 0;
            for (uint32_t slot = 0; slot < 16; slot++)
            {
                if ((samplerMask & (1u << slot)) == 0)
                    continue;
                const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH + slot * 6);
                if ((fetch0 & 3) != 2)
                    continue;
                const uint32_t base = Reg(SHADER_CONSTANT_FETCH + slot * 6 + 1) & 0x1FFFF000;
                const uint32_t mips = Reg(SHADER_CONSTANT_FETCH + slot * 6 + 5) & 0x1FFFF000;
                if (signature.texture == 0)
                    signature.texture = base;
                match |= DrawWatchTexture(base) || (mips != 0 && DrawWatchTexture(mips));
            }
        }

        void Streams(const VertexLayout* layout)
        {
            if (!active || layout == nullptr)
                return;
            for (uint32_t i = 0; i < layout->streamCount; i++)
            {
                if (layout->streams[i].fetchConstant == kConstantFetch)
                    continue;
                const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH + layout->streams[i].fetchConstant * 2);
                const uint32_t fetch1 = Reg(SHADER_CONSTANT_FETCH + layout->streams[i].fetchConstant * 2 + 1);
                if (signature.stream == 0)
                    signature.stream = fetch0 & 0x1FFFFFFC;
                match |= DrawWatchRange(fetch0 & 0x1FFFFFFC, fetch1 & 0x03FFFFFC);
            }
        }

        ~DrawWatchScope()
        {
            if (!active)
                return;
            if (match)
                ++g_drawWatch.counts[size_t(drop)];
            if (g_drawWatch.diff)
            {
                ++g_drawWatch.draws;
                g_drawWatch.current.try_emplace(signature.Key(), signature);
            }
        }
    };

    // A later tile's replay skipped by TileDedupBegin, counted like a draw.
    static void DrawWatchDedup(const GpuCP::DrawInfo& info)
    {
        const uint8_t* vsContainer = GpuCP::FindShaderContainer(info.vertexShaderAddress);
        DrawWatchScope scope(info, GpuCP::FindShaderContainer(info.pixelShaderAddress));
        scope.drop = DrawDrop::Dedup;
        if (vsContainer != nullptr)
            scope.Streams(GetVertexLayout(vsContainer, info.vertexShaderAddress));
    }

    static void DrawWatchEndFrame()
    {
        if (!Debug::kEnabled)
            return;
        static const char* s_env = Debug::Get("XENOS_DRAW_WATCH");
        static bool s_init = false;
        if (!s_init)
        {
            s_init = true;
            if (const char* v = Debug::Get("XENOS_DRAW_DIFF"))
            {
                g_drawWatch.diff = true;
                if (atoi(v) > 1)
                    g_drawWatch.diffListed = uint32_t(atoi(v));
            }
            DrawWatchParse(s_env);
        }
        if (s_env == nullptr && (g_frameIndex % 32) == 0)
        {
            std::string text;
            if (FILE* f = Debug::OpenLive("draw_watch"))
            {
                char buffer[512];
                const size_t n = fread(buffer, 1, sizeof(buffer) - 1, f);
                buffer[n] = 0;
                text = buffer;
                fclose(f);
            }
            static std::string s_live;
            if (text != s_live)
            {
                s_live = text;
                DrawWatchParse(text.c_str());
                LOGF_IMPL(Utility, "Xenos", "watch f{}: {} addresses", g_frameIndex, g_drawWatch.addresses.size());
            }
        }

        auto& watch = g_drawWatch;
        if (!watch.addresses.empty())
        {
            std::string dropped;
            for (size_t i = 1; i < size_t(DrawDrop::Count); i++)
                if (watch.counts[i] != 0)
                    dropped += fmt::format(" {} {}", kDrawDropNames[i], watch.counts[i]);
            uint32_t issued = 0;
            for (uint32_t c : watch.counts)
                issued += c;
            LOGF_IMPL(Utility, "Xenos", "watch f{} t{}: issued {} drawn {}{}", g_frameIndex, SDL_GetTicks(), issued,
                watch.counts[size_t(DrawDrop::Drawn)], dropped);
        }
        std::fill(std::begin(watch.counts), std::end(watch.counts), 0);

        if (watch.diff)
        {
            auto list = [&watch](const std::unordered_map<uint64_t, DrawSignature>& from, const std::unordered_map<uint64_t, DrawSignature>& other, std::string& out)
            {
                // Non-indexed draws (sprites, particles, UI) come from dynamic vertex buffers at a new
                // address every frame: counted, but only indexed draws (models) are listed.
                uint32_t n = 0, indexed = 0;
                for (const auto& [key, s] : from)
                {
                    if (other.contains(key))
                        continue;
                    ++n;
                    if (s.index == 0)
                        continue;
                    if (indexed < watch.diffListed)
                        out += fmt::format(" [vs {:08X} ps {:08X} vb {:08X} ib {:08X} n {} tex {:08X}]", s.vs, s.ps, s.stream, s.index, s.count, s.texture);
                    ++indexed;
                }
                return std::pair{ n, indexed };
            };
            // With RELIBERTY_STREAM_TRACE: where new indexed draws appear and how faded they are.
            std::vector<float> addedDistance, addedFade;
            for (const auto& [key, s] : watch.current)
                if (s.index != 0 && s.distance >= 0.0f && s.distance < 5000.0f && !watch.previous.contains(key))
                {
                    addedDistance.push_back(s.distance);
                    addedFade.push_back(s.fade);
                }
            if (addedDistance.size() >= 3)
            {
                std::sort(addedDistance.begin(), addedDistance.end());
                std::sort(addedFade.begin(), addedFade.end());
                const size_t n = addedDistance.size();
                const size_t faded = size_t(std::count_if(addedFade.begin(), addedFade.end(), [](float f) { return f < 0.99f; }));
                LOGF_IMPL(Utility, "Xenos", "newdraws f{} t{}: {} indexed, distance p10 {:.0f} p50 {:.0f} p90 {:.0f} m, fade p10 {:.2f} p50 {:.2f}, {} below 1",
                    g_frameIndex, SDL_GetTicks(), n, addedDistance[n / 10], addedDistance[n / 2], addedDistance[n * 9 / 10], addedFade[n / 10], addedFade[n / 2], faded);
            }
            // How long draws stay faded (fade < 1, by signature) and how they are drawn meanwhile.
            static std::unordered_map<uint64_t, uint32_t> s_fading; // key -> first faded frame
            static std::vector<uint32_t> s_fadeFrames;
            static uint32_t s_fadedA2M = 0, s_fadedTest = 0, s_fadedNone = 0, s_opaqueA2M = 0;
            for (const auto& [key, s] : watch.current)
            {
                if (s.fade < 0.0f)
                    continue;
                if (s.fade < 0.99f)
                {
                    s_fading.try_emplace(key, g_frameIndex);
                    if (s.colorControl & 0x10) ++s_fadedA2M; else if (s.colorControl & 8) ++s_fadedTest; else ++s_fadedNone;
                }
                else
                {
                    if (s.colorControl & 0x10)
                        ++s_opaqueA2M;
                    if (auto it = s_fading.find(key); it != s_fading.end())
                    {
                        s_fadeFrames.push_back(g_frameIndex - it->second);
                        s_fading.erase(it);
                    }
                }
            }
            if ((g_frameIndex % 60) == 0 && (!s_fadeFrames.empty() || s_fadedA2M + s_fadedTest + s_fadedNone != 0))
            {
                std::sort(s_fadeFrames.begin(), s_fadeFrames.end());
                const size_t n = s_fadeFrames.size();
                LOGF_IMPL(Utility, "Xenos", "fades f{} t{}: {} finished, frames faded p10 {} p50 {} p90 {}; faded draws alpha-to-mask {} alpha test {} neither {}; opaque draws with alpha-to-mask {}; still fading {}",
                    g_frameIndex, SDL_GetTicks(), n, n ? s_fadeFrames[n / 10] : 0, n ? s_fadeFrames[n / 2] : 0, n ? s_fadeFrames[n * 9 / 10] : 0,
                    s_fadedA2M, s_fadedTest, s_fadedNone, s_opaqueA2M, s_fading.size());
                s_fadeFrames.clear();
                s_fadedA2M = s_fadedTest = s_fadedNone = s_opaqueA2M = 0;
            }
            std::string added, removed;
            const auto [addedCount, addedIndexed] = list(watch.current, watch.previous, added);
            const auto [removedCount, removedIndexed] = list(watch.previous, watch.current, removed);
            LOGF_IMPL(Utility, "Xenos", "drawdiff f{} t{}: draws {} unique {} +{} -{} indexed +{} -{} | added{} | removed{}", g_frameIndex, SDL_GetTicks(),
                watch.draws, watch.current.size(), addedCount, removedCount, addedIndexed, removedIndexed, added, removed);
            watch.previous.swap(watch.current);
            watch.current.clear();
            watch.draws = 0;
        }
    }

    // The sun shadow map's own viewport: a square of the guest 1280 map. Local-light tiles and the
    // 320-pitch reflection / blur passes are smaller or not square, and the scene is 1280x720.
    static bool SunShadowViewport()
    {
        const uint32_t vte = Reg(PA_CL_VTE_CNTL);
        float w, h;
        if ((vte & 0x3F) != 0)
        {
            w = 2.0f * std::fabs(RegF(PA_CL_VPORT_XSCALE));
            h = 2.0f * std::fabs(RegF(PA_CL_VPORT_YSCALE));
        }
        else
        {
            const uint32_t pitch = Reg(RB_SURFACE_INFO) & 0x3FFF;
            w = float(pitch);
            h = float(SurfaceHeight(pitch));
        }
        return w >= 1000.0f && std::fabs(w - h) < 1.0f;
    }

    static void Draw(const GpuCP::DrawInfo& info, bool depthOnly)
    {
        const uint8_t* vsContainer = GpuCP::FindShaderContainer(info.vertexShaderAddress);
        const uint8_t* psContainer = GpuCP::FindShaderContainer(info.pixelShaderAddress);
        DrawWatchScope watch(info, psContainer);
        // Depth-only passes (shadow casters) run with D3D's own stand-in pixel shader, which isn't
        // in any container. Nothing it outputs is written, so any pixel shader will do.
        const bool nullPixelShader = vsContainer != nullptr && psContainer == nullptr && info.pixelShaderAddress == 0 &&
            (depthOnly || (Reg(RB_COLOR_MASK) & 0xFFFF) == 0);
        if (vsContainer == nullptr || (psContainer == nullptr && !nullPixelShader))
        {
            if (info.vertexShaderAddress == 0 && IsClearDraw(info))
            {
                static const bool s_noClears = Debug::Get("XENOS_NO_DRAW_CLEARS") != nullptr;
                if (!s_noClears)
                    EmulateClear(depthOnly);
                return;
            }
            ++g_skippedDraws;
            watch.drop = DrawDrop::NoShader;
            if (TraceFrame())
                LOGF_IMPL(Utility, "Xenos", "trace f{} skipped draw vs 0x{:08X} ps 0x{:08X} imm {}/{} prim {} count {} colormask 0x{:X} mode 0x{:X} depthctl 0x{:08X} refmask 0x{:08X} bf 0x{:08X} depth edram 0x{:X} surface 0x{:X} modecntl 0x{:X}",
                    g_frameIndex, info.vertexShaderAddress, info.pixelShaderAddress, info.vertexShaderImmediateSize, info.pixelShaderImmediateSize,
                    info.primitiveType, info.count, Reg(RB_COLOR_MASK), Reg(RB_MODECONTROL), Reg(RB_DEPTHCONTROL), Reg(RB_STENCILREFMASK), Reg(RB_STENCILREFMASK_BF),
                    Reg(RB_DEPTH_INFO) & 0xFFF, Reg(RB_SURFACE_INFO), Reg(PA_SU_SC_MODE_CNTL));
            if (info.vertexShaderAddress == 0 || info.pixelShaderAddress == 0)
            {
                ++g_skipInternal;
                if (g_debug)
                {
                    static uint32_t s_logged = 0;
                    if ((s_logged++ % 20000) == 0)
                        LOGF_IMPL(Utility, "Xenos", "internal draw: vs 0x{:08X} ps 0x{:08X} vs imm {} dwords ps imm {} dwords prim {} count {} colormask 0x{:X} depthctl 0x{:08X} modecontrol 0x{:X} surface 0x{:X} depthOnly {}",
                            info.vertexShaderAddress, info.pixelShaderAddress, info.vertexShaderImmediateSize, info.pixelShaderImmediateSize,
                            info.primitiveType, info.count, Reg(RB_COLOR_MASK), Reg(RB_DEPTHCONTROL), Reg(0x2208), Reg(RB_SURFACE_INFO), depthOnly);
                }
                if (info.vertexShaderAddress != 0 && vsContainer != nullptr)
                    ++g_skipInternalPsOnly;
                else if (info.pixelShaderAddress != 0 && psContainer != nullptr)
                    ++g_skipInternalVsOnly;
            }
            else
            {
                ++g_skipNoShader;
                static uint32_t s_logged = 0;
                if (s_logged++ < 10)
                    LOGF_IMPL(Utility, "Xenos", "no shader for draw: vs 0x{:08X} ({}) ps 0x{:08X} ({})", info.vertexShaderAddress,
                        vsContainer != nullptr, info.pixelShaderAddress, psContainer != nullptr);
            }
            return;
        }

        const VertexLayout* layout = GetVertexLayout(vsContainer, info.vertexShaderAddress);
        if (layout == nullptr)
        {
            ++g_skippedDraws;
            ++g_skipLayout;
            watch.drop = DrawDrop::NoLayout;
            return;
        }
        watch.Streams(layout);

        if (const uint64_t binSelect = GpuCP::GetBinSelect(); binSelect != ~0ull)
        {
            // Some draws of a tile run without the window offset; keep the tile's non-zero one.
            const uint32_t offset = Reg(PA_SC_WINDOW_OFFSET);
            auto [it, inserted] = g_tileOffsets.try_emplace(binSelect);
            if (inserted || offset != 0)
                it->second = { int32_t(offset << 17) >> 17, int32_t((offset >> 16) << 17) >> 17 };
        }

        const uint32_t depthControl = Reg(RB_DEPTHCONTROL);
        const bool depthOrStencil = (depthControl & 0x7) != 0;

        // GTA IV's depth restore: an 8888 draw into the depth buffer's EDRAM that samples a depth
        // resolve texture as k_8_8_8_8 (copying the raw depth/stencil bits). Host depth textures
        // hold real depth, so remember the texture and restore from it when the depth is used.
        // Only slots the pixel shader samples count: fetch constants stay set after a pass, and
        // the phone screen UI (8888 at EDRAM 0, where the stale depth base also points) was taken
        // for a restore while the motion blur pass had left the depth texture in slot 6 (camera
        // turning), so it was never drawn and the phone showed old EDRAM contents.
        if (!depthOnly && (Reg(RB_COLOR_MASK) & 0xF) != 0 && ((Reg(RB_COLOR_INFO) >> 16) & 0xE) == 0 &&
            (Reg(RB_COLOR_INFO) & 0xFFF) == (Reg(RB_DEPTH_INFO) & 0xFFF))
        {
            const uint32_t samplerMask = PixelShaderSamplerMask(psContainer);
            for (uint32_t slot = 0; slot < 16; slot++)
            {
                if ((samplerMask & (1u << slot)) == 0)
                    continue;
                const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH + slot * 6), fetch1 = Reg(SHADER_CONSTANT_FETCH + slot * 6 + 1);
                if ((fetch0 & 3) != 2 || (fetch1 & 0x3F) != 6)
                    continue;
                auto it = g_resolveByAddress.find(fetch1 & 0x1FFFF000);
                if (it == g_resolveByAddress.end() || it->second == nullptr || !RenderFormatIsDepth(it->second->format))
                    continue;
                GuestSurface* color = GetColorSurface(0);
                if (color == nullptr)
                    break;
                NoteSurfaceWrite(color);
                g_pendingDepthRestores[color] = it->second;
                watch.drop = DrawDrop::Restore;
                if (TraceFrame())
                    LOGF_IMPL(Utility, "Xenos", "trace f{} restore draw: color edram 0x{:X} pitch {} from texture slot {} 0x{:08X} (serial {})", g_frameIndex,
                        Reg(RB_COLOR_INFO) & 0xFFF, Reg(RB_SURFACE_INFO) & 0x3FFF, slot, fetch1 & 0x1FFFF000, g_writeSerial);
                return;
            }
        }

        if (depthOrStencil)
            ResolveDepthAliasing();
        // The sun shadow pass (issue #48): draws on the square map viewport that use the pass's
        // depth or (conversion) the R32F map. Pending twin clears first: the map's clear starts the
        // pass. When the map's scale differs from the scene's, every surface the draw binds is
        // replaced by its stand-in (all of them are 1280x1280, or none is), and colour draws with a
        // zero mask (the colour-mode casters) bind no colour target, whose scene surface has the
        // scene's size.
        bool bindColor = !depthOnly;
        const bool bindDepth = depthOrStencil || depthOnly;
        FlushTwinClears(int32_t((Reg(RB_SURFACE_INFO) >> 16) & 3), bindColor ? GetColorSurface() : nullptr, bindDepth ? GetDepthSurface() : nullptr);
        bool sunShadowDraw = false;
        float shadowRasterScale = 0.0f;
        if ((g_sunShadowPass == SunShadowPass::Casters || g_sunShadowPass == SunShadowPass::Conversion) && SunShadowViewport())
        {
            GuestSurface* depthScene = bindDepth ? GetDepthSurface() : nullptr;
            GuestSurface* colorScene = bindColor && (Reg(RB_COLOR_MASK) & 0xFFFF) != 0 ? GetColorSurface() : nullptr;
            sunShadowDraw = (depthScene != nullptr && depthScene == g_sunShadowDepth) ||
                (g_sunShadowPass == SunShadowPass::Conversion && colorScene != nullptr && colorScene->format == RenderFormat::R32_FLOAT &&
                    SunShadowSurface(colorScene));
            if (sunShadowDraw && ShadowSeparate() && (depthScene == nullptr || SunShadowSurface(depthScene)) &&
                (colorScene == nullptr || SunShadowSurface(colorScene)) && (Reg(RB_COLOR_MASK) & 0xFFF0) == 0)
            {
                shadowRasterScale = ShadowMapScale();
                bindColor = colorScene != nullptr;
                g_bindColorOverride = colorScene != nullptr ? ShadowTarget(colorScene) : nullptr;
                g_bindDepthOverride = depthScene != nullptr ? ShadowTarget(depthScene) : nullptr;
            }
        }
        BindSurfaces(bindColor, bindDepth);
        g_bindColorOverride = nullptr;
        g_bindDepthOverride = nullptr;

        // Shaders and declaration.
        GuestShader* vs = GetShader(vsContainer, ResourceType::VertexShader);
        // RELIBERTY_XENOS_LIGHT_LOG: one line per frame with the camera (VS c12-c15 of the deferred
        // base pass, deferred_lighting/0 + /21 or /23) and every deferred light volume draw, the
        // stencil-marking draws (colour mask 0) included (deferred_lighting/25, /26, /27, /30, /33,
        // /35, /49: VS c208.x type, c209 position, c212.x radius, c210 direction, c216.x cone angle,
        // plus scissor, depth control and hashes of the volume's vertex stream and constants), to
        // check the game's light culling over time.
        // Texture log: a `cut` line when the camera (VS c15 position and the c14 axis of the sun pass, see the
        // light log below) jumps between two frames, so uploads and file reads can be counted from the
        // first frame of a cutscene shot or a teleport.
        static uint32_t s_cameraFrame = UINT32_MAX;
        // RELIBERTY_STREAM_TRACE: the render camera (VS c15 of the deferred base pass), compared
        // with the game's streaming focus in patches/gta4_streaming_trace.cpp (issue #34).
        static const bool s_streamTrace = Debug::Get("STREAM_TRACE") != nullptr;
        if (s_streamTrace && psContainer != nullptr && g_streamTraceCameraFrame != g_frameIndex)
        {
            GuestShader* basePs = GetShader(psContainer, ResourceType::PixelShader);
            const std::string_view ps(basePs != nullptr && basePs->shaderCacheEntry != nullptr ? basePs->shaderCacheEntry->filename : "");
            if (ps == "shaders/deferred_lighting/21.xsh" || ps == "shaders/deferred_lighting/23.xsh")
            {
                const auto* aluRaw = reinterpret_cast<const uint32_t*>(g_memory.base + 0x7FC80000 + SHADER_CONSTANT_ALU * 4);
                for (uint32_t i = 0; i < 3; i++)
                    g_streamTraceCamera[i] = std::bit_cast<float>(ByteSwap(aluRaw[15 * 4 + i]));
                g_streamTraceCameraFrame = g_frameIndex;
            }
        }
        if (s_cameraFrame != g_frameIndex && psContainer != nullptr && TextureLogEnabled())
        {
            GuestShader* sunPs = GetShader(psContainer, ResourceType::PixelShader);
            const std::string_view ps(sunPs != nullptr && sunPs->shaderCacheEntry != nullptr ? sunPs->shaderCacheEntry->filename : "");
            if (ps == "shaders/deferred_lighting/21.xsh" || ps == "shaders/deferred_lighting/23.xsh")
            {
                static float s_camera[6]{};
                static bool s_haveCamera = false;
                const auto* aluRaw = reinterpret_cast<const uint32_t*>(g_memory.base + 0x7FC80000 + SHADER_CONSTANT_ALU * 4);
                float camera[6];
                for (uint32_t i = 0; i < 3; i++)
                {
                    camera[i] = std::bit_cast<float>(ByteSwap(aluRaw[15 * 4 + i]));
                    camera[3 + i] = std::bit_cast<float>(ByteSwap(aluRaw[14 * 4 + i]));
                }
                const float moved = std::sqrt((camera[0] - s_camera[0]) * (camera[0] - s_camera[0]) + (camera[1] - s_camera[1]) * (camera[1] - s_camera[1]) +
                    (camera[2] - s_camera[2]) * (camera[2] - s_camera[2]));
                const float facing = camera[3] * s_camera[3] + camera[4] * s_camera[4] + camera[5] * s_camera[5];
                // A jump between consecutive frames, or the first scene after frames without one (menus, fades).
                if (s_haveCamera && s_cameraFrame + 1 == g_frameIndex && (moved > 3.0f || facing < 0.7f))
                    LOGF_IMPL(Utility, "Xenos", "texlog f{} t{} cut moved {:.1f} m axis dot {:.2f} at {:.1f} {:.1f} {:.1f}", g_frameIndex, SDL_GetTicks(),
                        moved, facing, camera[0], camera[1], camera[2]);
                else if (!s_haveCamera)
                    LOGF_IMPL(Utility, "Xenos", "texlog f{} t{} first scene at {:.1f} {:.1f} {:.1f}", g_frameIndex, SDL_GetTicks(), camera[0], camera[1], camera[2]);
                else if (s_cameraFrame + 1 != g_frameIndex)
                    LOGF_IMPL(Utility, "Xenos", "texlog f{} t{} cut after {} frames without a scene at {:.1f} {:.1f} {:.1f}", g_frameIndex, SDL_GetTicks(),
                        g_frameIndex - s_cameraFrame - 1, camera[0], camera[1], camera[2]);
                memcpy(s_camera, camera, sizeof(camera));
                s_haveCamera = true;
                s_cameraFrame = g_frameIndex;
            }
        }
        static const bool s_lightLog = Debug::Get("XENOS_LIGHT_LOG") != nullptr;
        if (s_lightLog && psContainer != nullptr)
        {
            static std::string s_line;
            static uint32_t s_lineFrame = UINT32_MAX;
            if (s_lineFrame != g_frameIndex)
            {
                if (!s_line.empty())
                    LOGF_IMPL(Utility, "Xenos", "lights f{}:{}", s_lineFrame, s_line);
                s_line.clear();
                s_lineFrame = g_frameIndex;
            }
            GuestShader* lightPs = GetShader(psContainer, ResourceType::PixelShader);
            const char* psName = lightPs != nullptr && lightPs->shaderCacheEntry != nullptr ? lightPs->shaderCacheEntry->filename : "";
            const auto* aluRaw = reinterpret_cast<const uint32_t*>(g_memory.base + 0x7FC80000 + SHADER_CONSTANT_ALU * 4);
            auto c = [&](uint32_t reg, uint32_t k) { return std::bit_cast<float>(ByteSwap(aluRaw[reg * 4 + k])); };
            const std::string_view ps(psName);
            if (ps == "shaders/deferred_lighting/21.xsh" || ps == "shaders/deferred_lighting/23.xsh")
            {
                if (s_line.find(" cam") == std::string::npos)
                    s_line += fmt::format(" cam {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.3f} {:.3f} {:.3f} |",
                        c(12, 0), c(12, 1), c(12, 2), c(13, 0), c(13, 1), c(13, 2), c(14, 0), c(14, 1), c(14, 2), c(15, 0), c(15, 1), c(15, 2));
            }
            else if (ps == "shaders/deferred_lighting/25.xsh" || ps == "shaders/deferred_lighting/26.xsh" || ps == "shaders/deferred_lighting/27.xsh" ||
                ps == "shaders/deferred_lighting/30.xsh" || ps == "shaders/deferred_lighting/33.xsh" || ps == "shaders/deferred_lighting/35.xsh" ||
                ps == "shaders/deferred_lighting/49.xsh")
            {
                const uint32_t tl = Reg(PA_SC_WINDOW_SCISSOR_TL), br = Reg(PA_SC_WINDOW_SCISSOR_BR);
                // Hash the volume's vertex stream: the lights are static, so it should not change.
                uint64_t streamHash = 0;
                uint32_t streamVerts = 0;
                if (const VertexLayout* vl = GetVertexLayout(vsContainer, info.vertexShaderAddress);
                    vl != nullptr && vl->streamCount > 0 && vl->streams[0].fetchConstant != kConstantFetch)
                {
                    const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH + vl->streams[0].fetchConstant * 2);
                    const uint32_t fetch1 = Reg(SHADER_CONSTANT_FETCH + vl->streams[0].fetchConstant * 2 + 1);
                    const uint32_t size = fetch1 & 0x03FFFFFC;
                    const uint32_t stride = vl->streams[0].stride;
                    if (stride != 0 && size != 0 && size <= 0x200000)
                    {
                        const uint8_t* data = g_memory.base + GpuCP::GpuToGuest(fetch0 & 0x1FFFFFFC);
                        streamHash = XXH3_64bits(data, size);
                        streamVerts = size / stride;
                    }
                }
                const uint64_t constantsHash = XXH3_64bits(aluRaw + 208 * 4, (222 - 208) * 4 * sizeof(uint32_t));
                s_line += fmt::format(" {} {:g} {:.2f} {:.2f} {:.2f} {:.2f} {:.2f} {:.2f} {:.2f} {:.3f} {:.2f} {:.2f} {:.2f} {:.2f} sc{},{}-{},{}.{:08X} cm{:X} h{:016X}v{} ch{:016X};",
                    ps.substr(26, 2), c(208, 0), c(209, 0), c(209, 1), c(209, 2), c(212, 0), c(210, 0), c(210, 1), c(210, 2), c(216, 0),
                    c(219, 0), c(219, 1), c(219, 2), c(219, 3), tl & 0x7FFF, (tl >> 16) & 0x7FFF, br & 0x7FFF, (br >> 16) & 0x7FFF, Reg(RB_DEPTHCONTROL), Reg(RB_COLOR_MASK),
                    streamHash, streamVerts, constantsHash);
            }
        }
        if (TraceFrame())
        {
            GuestShader* tracePs = psContainer != nullptr ? GetShader(psContainer, ResourceType::PixelShader) : nullptr;
            LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} shaders vs {} ps {} bools {:08X} {:08X}", g_frameIndex, g_draws.load(),
                vs && vs->shaderCacheEntry ? vs->shaderCacheEntry->filename : "?",
                tracePs && tracePs->shaderCacheEntry ? tracePs->shaderCacheEntry->filename : "?", Reg(SHADER_CONSTANT_BOOL), Reg(SHADER_CONSTANT_BOOL + 4));

            // RELIBERTY_XENOS_TRACE_CONSTANTS=<substring>[,...]: also print the non-zero float constants
            // (VS c0-255, PS c0-255) of traced draws whose vs or ps file name contains one of them.
            static const std::vector<std::string> s_constantPatterns = []
            {
                std::vector<std::string> patterns;
                if (const char* v = Debug::Get("XENOS_TRACE_CONSTANTS"))
                {
                    std::string text(v);
                    for (size_t start = 0; start <= text.size();)
                    {
                        const size_t end = std::min(text.find(',', start), text.size());
                        if (end > start)
                            patterns.push_back(text.substr(start, end - start));
                        start = end + 1;
                    }
                }
                return patterns;
            }();
            auto matches = [&](GuestShader* shader)
            {
                if (shader == nullptr || shader->shaderCacheEntry == nullptr)
                    return false;
                const std::string_view name = shader->shaderCacheEntry->filename;
                for (const auto& pattern : s_constantPatterns)
                    if (name.find(pattern) != std::string_view::npos)
                        return true;
                return false;
            };
            // Without patterns, every traced draw logs its float constants as a delta: the first draw
            // of a traced frame all non-zero ones ("constants:"), later draws only the registers that
            // changed since the previous draw ("constants changed:"). tools/trace_constants.py
            // rebuilds the full set of any draw from that.
            if (s_constantPatterns.empty())
            {
                const auto* aluRaw = reinterpret_cast<const uint32_t*>(g_memory.base + 0x7FC80000 + SHADER_CONSTANT_ALU * 4);
                static uint32_t s_last[0x800];
                static uint32_t s_lastFrame = UINT32_MAX;
                const bool full = s_lastFrame != g_frameIndex;
                s_lastFrame = g_frameIndex;
                for (uint32_t stage = 0; stage < 2; stage++)
                {
                    std::string line;
                    for (uint32_t c = 0; c < 256; c++)
                    {
                        uint32_t* last = s_last + stage * 0x400 + c * 4;
                        const uint32_t* raw = aluRaw + stage * 0x400 + c * 4;
                        uint32_t v[4];
                        for (uint32_t i = 0; i < 4; i++)
                            v[i] = ByteSwap(raw[i]);
                        const bool changed = memcmp(v, last, sizeof(v)) != 0;
                        memcpy(last, v, sizeof(v));
                        if (full ? (v[0] | v[1] | v[2] | v[3]) == 0 : !changed)
                            continue;
                        line += fmt::format(" c{}=({:.6g} {:.6g} {:.6g} {:.6g})", c, std::bit_cast<float>(v[0]), std::bit_cast<float>(v[1]),
                            std::bit_cast<float>(v[2]), std::bit_cast<float>(v[3]));
                    }
                    if (full || !line.empty())
                        LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} {} constants{}:{}", g_frameIndex, g_draws.load(), stage == 0 ? "vs" : "ps",
                            full ? "" : " changed", line);
                }
            }
            else if (matches(vs) || matches(tracePs))
            {
                const auto* aluRaw = reinterpret_cast<const uint32_t*>(g_memory.base + 0x7FC80000 + SHADER_CONSTANT_ALU * 4);
                float alu[0x800];
                for (uint32_t i = 0; i < 0x800; i++)
                    alu[i] = std::bit_cast<float>(ByteSwap(aluRaw[i]));
                for (uint32_t stage = 0; stage < 2; stage++)
                {
                    std::string line;
                    for (uint32_t c = 0; c < 256; c++)
                    {
                        const float* v = alu + stage * 0x400 + c * 4;
                        if (v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f && v[3] == 0.0f)
                            continue;
                        line += fmt::format(" c{}=({:.5g} {:.5g} {:.5g} {:.5g})", c, v[0], v[1], v[2], v[3]);
                    }
                    LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} {} constants:{}", g_frameIndex, g_draws.load(), stage == 0 ? "vs" : "ps", line);
                }
            }
        }
        bool shadowMapGeometry = false; // sector markings and casters of the sun shadow map
        if (depthOnly)
        {
            const uint32_t depthControl = Reg(RB_DEPTHCONTROL);
            const bool stencil = (depthControl & 1) != 0;
            const uint32_t func = (depthControl >> 8) & 7, zpass = (depthControl >> 14) & 7;
            if (stencil && func == 7 && zpass == 2) // sector marking: ALWAYS / REPLACE
            {
                if (!g_casterState.inMarking)
                {
                    ++g_casterState.batch;
                    g_casterState.inMarking = true;
                }
                shadowMapGeometry = true;
            }
            else if (stencil && func == 2 && g_casterState.batch != 0) // casters: EQUAL 0x7F
            {
                g_casterState.inMarking = false;
                shadowMapGeometry = true;
                const uint32_t index = g_casterState.casters++;
                const auto& skip = g_casterSkip;
                const uint32_t key = skip.byBatch ? g_casterState.batch : index;
                const bool skinned = vs != nullptr && vs->shaderCacheEntry != nullptr && strcmp(vs->shaderCacheEntry->filename, "shaders/shadowzdir/1.xsh") == 0;
                if (TraceFrame())
                    LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} caster batch {} index {}{}", g_frameIndex, g_draws.load(), g_casterState.batch, index, skinned ? " skinned" : "");
                if (skip.active && (skip.skinnedOnly ? skinned : (key >= skip.first && key <= skip.last)))
                {
                    watch.drop = DrawDrop::Debug;
                    return;
                }
            }
        }
        bool barrierBefore = false;
        if (!g_skipShaders.empty() || !g_barrierShaders.empty())
        {
            GuestShader* skipPs = psContainer != nullptr ? GetShader(psContainer, ResourceType::PixelShader) : nullptr;
            std::string names = std::string(vs && vs->shaderCacheEntry ? vs->shaderCacheEntry->filename : "?") + "|" +
                (skipPs && skipPs->shaderCacheEntry ? skipPs->shaderCacheEntry->filename : "?");
            for (const auto& pattern : g_skipShaders)
                if (names.find(pattern) != std::string::npos)
                {
                    watch.drop = DrawDrop::Debug;
                    return;
                }
            barrierBefore = MatchesShaderPatterns(g_barrierShaders, names);
        }
        if (TraceFrame() && psContainer != nullptr)
        {
            // Sun pass (deferred_lighting/21): all pixel shader constants, for offline shadow analysis.
            GuestShader* tracePs = GetShader(psContainer, ResourceType::PixelShader);
            if (tracePs && tracePs->shaderCacheEntry && strcmp(tracePs->shaderCacheEntry->filename, "shaders/deferred_lighting/21.xsh") == 0)
            {
                for (uint32_t c = 0; c < 256; c += 4)
                {
                    std::string text;
                    for (uint32_t i = c; i < c + 4; i++)
                        text += fmt::format(" c{} ({:.6g} {:.6g} {:.6g} {:.6g})", i, RegF(SHADER_CONSTANT_ALU + (256 + i) * 4), RegF(SHADER_CONSTANT_ALU + (256 + i) * 4 + 1),
                            RegF(SHADER_CONSTANT_ALU + (256 + i) * 4 + 2), RegF(SHADER_CONSTANT_ALU + (256 + i) * 4 + 3));
                    LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} psconst{}", g_frameIndex, g_draws.load(), text);
                }
            }
        }
        GuestShader* ps = nullptr;
        if (nullPixelShader)
        {
            static GuestShader* s_nullShader = nullptr;
            if (s_nullShader == nullptr)
            {
                s_nullShader = g_userHeap.AllocPhysical<GuestShader>(ResourceType::PixelShader);
                s_nullShader->shader = ::g_device->createShader(g_xenos_debug_ps_spirv, sizeof(g_xenos_debug_ps_spirv), "shaderMain", RenderShaderFormat::SPIRV);
            }
            ps = s_nullShader;
            ++g_nullPixelShaderDraws;
        }
        else
        {
            ps = GetShader(psContainer, ResourceType::PixelShader);
            if (g_frameSummaryEnabled && ps != nullptr && ps->shaderCacheEntry != nullptr &&
                strcmp(ps->shaderCacheEntry->filename, "shaders/rage_postfx/5.xsh") == 0)
                g_frameSummary.exposure = RegF(SHADER_CONSTANT_ALU + (256 + 208) * 4);
            if (g_frameSummaryEnabled && ps != nullptr && ps->shaderCacheEntry != nullptr &&
                strcmp(ps->shaderCacheEntry->filename, "shaders/rage_postfx/6.xsh") == 0)
            {
                for (uint32_t i = 0; i < 4; i++)
                    g_frameSummary.adapt[i] = RegF(SHADER_CONSTANT_ALU + (256 + 208 + i) * 4);
            }
            if (g_frameSummaryEnabled && ps != nullptr && ps->shaderCacheEntry != nullptr &&
                strcmp(ps->shaderCacheEntry->filename, "shaders/deferred_lighting/21.xsh") == 0 && (Reg(RB_COLOR_MASK) & 0xF) != 0)
            {
                if (g_frameSummary.sunDraws++ == 0)
                {
                    g_frameSummary.slot6 = Reg(SHADER_CONSTANT_FETCH + 6 * 6 + 1) & 0x1FFFF000;
                    g_frameSummary.slot6Format = Reg(SHADER_CONSTANT_FETCH + 6 * 6 + 1) & 0x3F;
                    for (uint32_t i = 0; i < 4; i++)
                    {
                        g_frameSummary.reflectionParams[i] = RegF(SHADER_CONSTANT_ALU + (256 + 209) * 4 + i);
                        g_frameSummary.globalScalars[i] = RegF(SHADER_CONSTANT_ALU + (256 + 39) * 4 + i);
                    }
                }
            }
        }
        // Draws that write no color (depth-only passes: shadow maps, Z prepass) don't need a pixel
        // shader unless it can discard pixels (kill, alpha test) or writes depth. Without one the
        // GPU takes its fast depth-only path; running the game's pixel shaders for ~2000 shadow
        // casters a frame cost ~8 ms of GPU time outdoors.
        if (depthOnly)
        {
            ++g_depthOnlyDraws;
            g_depthOnlyIndices += info.count;
            if (info.count < 300)
                ++g_depthOnlySmall;
        }
        static const bool s_keepDepthOnlyPs = Debug::Get("XENOS_DEPTH_ONLY_PS") != nullptr;
        if (!s_keepDepthOnlyPs && (depthOnly || (Reg(RB_COLOR_MASK) & 0xFFFF) == 0))
        {
            const uint32_t colorControl = Reg(RB_COLORCONTROL);
            bool needed = ((colorControl & 8) && (colorControl & 7) != 7) || (colorControl & 0x10);
            if (ps != nullptr && ps->shaderCacheEntry != nullptr &&
                (ps->shaderCacheEntry->specConstantsMask & SHADER_TRAIT_MASK) != 0)
                needed = true;
            if (!needed)
            {
                ps = nullptr;
                ++g_depthOnlyNoPs;
            }
        }
        static const bool s_debugPs = Debug::Get("XENOS_DEBUG_PS") != nullptr;
        // XENOS_DEBUG_PS_SHADER=<name>: the same magenta (alpha 1, all targets) for draws whose pixel
        // shader file name contains <name>, to see where (and whether) a pass writes.
        static const char* s_debugPsShader = Debug::Get("XENOS_DEBUG_PS_SHADER");
        const bool debugThisPs = s_debugPsShader != nullptr && ps != nullptr && ps->shaderCacheEntry != nullptr &&
            strstr(ps->shaderCacheEntry->filename, s_debugPsShader) != nullptr;
        if (debugThisPs || (s_debugPs && (Reg(RB_SURFACE_INFO) & 0x30000) != 0 && info.indexAddress != 0 && info.count > 6))
        {
            static GuestShader* s_debugShader = nullptr;
            if (s_debugShader == nullptr)
            {
                s_debugShader = g_userHeap.AllocPhysical<GuestShader>(ResourceType::PixelShader);
                s_debugShader->shader = ::g_device->createShader(g_xenos_debug_ps_spirv, sizeof(g_xenos_debug_ps_spirv), "shaderMain", RenderShaderFormat::SPIRV);
            }
            ps = s_debugShader;
        }
        SetVertexShader(g_device, vs);
        SetPixelShader(g_device, ps);
        SetVertexDeclaration(g_device, layout->declaration);
        if (TraceFrame())
        {
            std::string elements;
            for (uint32_t i = 0; i + 1 < layout->declaration->vertexElementCount; i++)
            {
                const auto& e = layout->declaration->vertexElements[i];
                elements += fmt::format(" [u{}.{} t0x{:X} s{} o{}]", uint32_t(e.usage), uint32_t(e.usageIndex), uint32_t(e.type), uint32_t(e.stream), uint32_t(e.offset));
            }
            std::string streams;
            for (uint32_t i = 0; i < layout->streamCount; i++)
                streams += layout->streams[i].fetchConstant == kConstantFetch ? std::string(" (constants)") :
                    fmt::format(" (c{} stride {} addr 0x{:08X})", layout->streams[i].fetchConstant, layout->streams[i].stride,
                    Reg(SHADER_CONSTANT_FETCH + layout->streams[i].fetchConstant * 2) & 0x1FFFFFFC);
            LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} layout{} streams{}", g_frameIndex, g_draws.load(), elements, streams);
            // The first vertices of each stream as guest (big endian) 32-bit words, e.g. to check
            // packed normals against the shader math offline.
            for (uint32_t i = 0; i < layout->streamCount; i++)
            {
                if (layout->streams[i].fetchConstant == kConstantFetch)
                    continue;
                const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH + layout->streams[i].fetchConstant * 2);
                const uint32_t fetch1 = Reg(SHADER_CONSTANT_FETCH + layout->streams[i].fetchConstant * 2 + 1);
                const uint32_t stride = layout->streams[i].stride, size = fetch1 & 0x03FFFFFC;
                if (stride == 0 || stride > 256)
                    continue;
                const uint8_t* data = g_memory.base + GpuCP::GpuToGuest(fetch0 & 0x1FFFFFFC);
                std::string text;
                for (uint32_t v = 0; v < 3 && size_t(v + 1) * stride <= size; v++)
                {
                    text += fmt::format(" v{}:", v);
                    for (uint32_t w = 0; w + 4 <= stride; w += 4)
                    {
                        uint32_t word;
                        memcpy(&word, data + size_t(v) * stride + w, 4);
                        text += fmt::format(" {:08X}", ByteSwap(word));
                    }
                }
                LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} stream {} vertices{}", g_frameIndex, g_draws.load(), i, text);
            }
            // Skinned shadow casters: the vertex shader constants (bones from c64).
            if (vs != nullptr && vs->shaderCacheEntry != nullptr && strcmp(vs->shaderCacheEntry->filename, "shaders/shadowzdir/1.xsh") == 0)
            {
                // Highest bone index in the vertex data (BLENDINDICES bytes): the palette it needs.
                for (uint32_t i = 0; i + 1 < layout->declaration->vertexElementCount; i++)
                {
                    const auto& e = layout->declaration->vertexElements[i];
                    if (e.usage != 2 || e.stream >= layout->streamCount || layout->streams[e.stream].fetchConstant == kConstantFetch)
                        continue;
                    const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH + layout->streams[e.stream].fetchConstant * 2);
                    const uint32_t fetch1 = Reg(SHADER_CONSTANT_FETCH + layout->streams[e.stream].fetchConstant * 2 + 1);
                    const uint32_t stride = layout->streams[e.stream].stride;
                    const uint32_t size = fetch1 & 0x03FFFFFC;
                    uint32_t maxBone = 0, vertices = stride != 0 ? size / stride : 0;
                    const uint8_t* data = g_memory.base + GpuCP::GpuToGuest(fetch0 & 0x1FFFFFFC);
                    for (uint32_t v = 0; v < vertices; v++)
                        for (uint32_t b = 0; b < 4; b++)
                            maxBone = std::max<uint32_t>(maxBone, data[size_t(v) * stride + e.offset + b]);
                    LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} skinned: {} vertices, highest bone {} (palette c64-c{})", g_frameIndex, g_draws.load(),
                        vertices, maxBone, 64 + maxBone * 3 + 2);
                    break;
                }
                for (uint32_t c = 0; c < 256; c += 4)
                {
                    std::string text;
                    for (uint32_t i = c; i < c + 4; i++)
                        text += fmt::format(" c{} ({:.6g} {:.6g} {:.6g} {:.6g})", i, RegF(SHADER_CONSTANT_ALU + i * 4), RegF(SHADER_CONSTANT_ALU + i * 4 + 1),
                            RegF(SHADER_CONSTANT_ALU + i * 4 + 2), RegF(SHADER_CONSTANT_ALU + i * 4 + 3));
                    LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} vsconst{}", g_frameIndex, g_draws.load(), text);
                }
            }
        }
        if (g_debug && !layout->dataLogged && layout->streamCount != 0 && layout->streams[0].fetchConstant != kConstantFetch)
        {
            // First draw with this layout: raw big-endian words of the first vertices of stream 0.
            layout->dataLogged = true;
            const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH + layout->streams[0].fetchConstant * 2);
            const uint32_t address = fetch0 & 0x1FFFFFFC;
            const uint32_t stride = layout->streams[0].stride;
            const auto* words = reinterpret_cast<const be<uint32_t>*>(g_memory.base + GpuCP::GpuToGuest(address));
            for (uint32_t v = 0; v < 3 && stride != 0; v++)
            {
                std::string text;
                for (uint32_t w = 0; w < stride / 4; w++)
                    text += fmt::format(" {:08X}", uint32_t(words[v * (stride / 4) + w]));
                LOGF_IMPL(Utility, "Xenos", "layout {:p} vertex {}:{}", (const void*)layout, v, text);
            }
        }
        if (!g_debugNoTextures)
            BindTextures();

        // Constants, booleans and fetch constants (sampler state), uploaded through the device.
        // The device keeps constants big endian (video.cpp byte swaps them on upload), which is
        // exactly how the register file is stored in guest memory.
        // Only what the command stream changed since the last translated draw is copied (the CP
        // tracks writes per 4-register block, sampler slot and boolean set); copying and uploading
        // all 512 constants and 16 samplers for every draw was the CP thread's main cost.
        const auto* aluConstants = reinterpret_cast<const uint32_t*>(g_memory.base + 0x7FC80000 + SHADER_CONSTANT_ALU * 4);
        static const bool s_fullConstants = Debug::Get("XENOS_FULL_CONSTANTS") != nullptr;
        GpuCP::ConstantDirty dirtyConstants = GpuCP::TakeConstantDirty();
        // The host keeps pixel constants c0-c223 (56 blocks); FlushRenderStateForMainThread clamps
        // to that and would compute a negative size for blocks above it alone.
        dirtyConstants.pixel &= (1ull << 56) - 1;
        static bool s_constantsInitialized = false;
        if (!s_constantsInitialized || s_fullConstants)
        {
            s_constantsInitialized = true;
            dirtyConstants.vertex = ~0ull;
            dirtyConstants.pixel = (1ull << 56) - 1;
            dirtyConstants.fetch = ~0u;
            dirtyConstants.booleans = true;
        }
        for (uint64_t bits = dirtyConstants.vertex; bits != 0; bits &= bits - 1)
        {
            const uint32_t block = std::countr_zero(bits);
            memcpy(&g_device->vertexShaderFloatConstants[block * 16], aluConstants + block * 16, 64);
        }
        for (uint64_t bits = dirtyConstants.pixel; bits != 0; bits &= bits - 1)
        {
            const uint32_t block = std::countr_zero(bits);
            memcpy(&g_device->pixelShaderFloatConstants[block * 16], aluConstants + 0x400 + block * 16, 64);
        }
        if (dirtyConstants.booleans)
        {
            g_device->vertexShaderBoolConstants[0] = Reg(SHADER_CONSTANT_BOOL);
            g_device->pixelShaderBoolConstants[0] = Reg(SHADER_CONSTANT_BOOL + 4);
            g_device->dirtyFlags[3] = g_device->dirtyFlags[3].get() | 0x2;
        }
        uint64_t samplerDirty = 0;
        for (uint32_t i = 0; i < 16; i++)
        {
            if ((dirtyConstants.fetch >> i) & 1)
            {
                for (uint32_t j = 0; j < 6; j++)
                    g_device->samplerStates[i].data[j] = Reg(SHADER_CONSTANT_FETCH + i * 6 + j);
                samplerDirty |= 0x8000000000000000ull >> (i + 20);
            }
        }
        // Diagnostic: RELIBERTY_XENOS_FIXED_EXPOSURE=<lum> clamps the luminance adaptation pass
        // (rage_postfx/6: AdaptedLumMin/Max, c210/c211) to one value, i.e. a fixed exposure.
        {
            static const float s_fixedExposure = [] { const char* v = Debug::Get("XENOS_FIXED_EXPOSURE"); return v != nullptr ? float(atof(v)) : 0.0f; }();
            static bool s_exposureOverridden = false;
            if (s_fixedExposure > 0.0f)
            {
                const bool adapt = ps != nullptr && ps->shaderCacheEntry != nullptr && strcmp(ps->shaderCacheEntry->filename, "shaders/rage_postfx/6.xsh") == 0;
                if (s_exposureOverridden)
                {
                    memcpy(&g_device->pixelShaderFloatConstants[52 * 16], aluConstants + 0x400 + 52 * 16, 64);
                    dirtyConstants.pixel |= 1ull << 52;
                    s_exposureOverridden = false;
                }
                if (adapt)
                {
                    uint32_t bits;
                    memcpy(&bits, &s_fixedExposure, 4);
                    g_device->pixelShaderFloatConstants[210 * 4] = ByteSwap(bits);
                    g_device->pixelShaderFloatConstants[211 * 4] = ByteSwap(bits);
                    dirtyConstants.pixel |= 1ull << 52;
                    s_exposureOverridden = true;
                }
            }
        }
        // Blocks changed by the debug ps_const overrides below for the previous draw.
        static std::vector<uint32_t> g_psConstRestoreBlocks;
        for (uint32_t block : g_psConstRestoreBlocks)
        {
            memcpy(&g_device->pixelShaderFloatConstants[block * 16], aluConstants + 0x400 + block * 16, 64);
            dirtyConstants.pixel |= 1ull << block;
        }
        g_psConstRestoreBlocks.clear();
        // Experiment: RELIBERTY_XENOS_EXPOSURE_SCALE=<k> (or a number in <debug dir>/exposure_scale, read
        // live) darkens the tone map as if the adapted luminance were k times higher: the final pass
        // (rage_postfx/12) divides ToneMapParams.y (c212.y) by k.
        {
            static bool s_toneMapOverridden = false;
            static uint32_t s_lastOverriddenBlock = 53;
            if (s_toneMapOverridden)
            {
                memcpy(&g_device->pixelShaderFloatConstants[s_lastOverriddenBlock * 16], aluConstants + 0x400 + s_lastOverriddenBlock * 16, 64);
                dirtyConstants.pixel |= 1ull << s_lastOverriddenBlock;
                s_toneMapOverridden = false;
            }
            // ToneMapParams register of each tone mapping variant (13/15/17/19: with motion blur,
            // used while the camera turns quickly; 22: another final pass).
            static const std::pair<const char*, uint32_t> s_toneMapRegisters[] = {
                { "shaders/rage_postfx/12.xsh", 212 }, { "shaders/rage_postfx/13.xsh", 217 },
                { "shaders/rage_postfx/14.xsh", 212 }, { "shaders/rage_postfx/15.xsh", 217 },
                { "shaders/rage_postfx/16.xsh", 212 }, { "shaders/rage_postfx/17.xsh", 217 },
                { "shaders/rage_postfx/18.xsh", 212 }, { "shaders/rage_postfx/19.xsh", 217 },
                { "shaders/rage_postfx/22.xsh", 209 } };
            if (ps != nullptr && ps->shaderCacheEntry != nullptr)
            {
                for (const auto& [name, reg] : s_toneMapRegisters)
                {
                    if (strcmp(ps->shaderCacheEntry->filename, name) == 0)
                    {
                        g_lastFinalPass = name;
                        break;
                    }
                }
            }
            const float scale = g_exposureScale;
            if (scale > 0.0f && scale != 1.0f && ps != nullptr && ps->shaderCacheEntry != nullptr)
            {
                for (const auto& [name, reg] : s_toneMapRegisters)
                {
                    if (strcmp(ps->shaderCacheEntry->filename, name) != 0)
                        continue;
                    const float value = RegF(SHADER_CONSTANT_ALU + (256 + reg) * 4 + 1) / scale;
                    uint32_t bits;
                    memcpy(&bits, &value, 4);
                    g_device->pixelShaderFloatConstants[reg * 4 + 1] = ByteSwap(bits);
                    s_lastOverriddenBlock = reg / 4;
                    dirtyConstants.pixel |= 1ull << s_lastOverriddenBlock;
                    s_toneMapOverridden = true;
                    break;
                }
            }
        }
        // The film grain, when temporal AA will put it on afterwards (TaaGrain). Whether it runs is only
        // known further below: it does when it did in the last frame, and where that is wrong one
        // frame has no grain.
        if (const uint32_t reg = g_temporalAA && g_taaLastFrame + 1 == g_frameIndex ? GrainRegister(PostFxShader(ps)) : 0; reg != 0)
        {
            const uint32_t noise = reg + 4;
            g_taaGrainStrength = RegF(SHADER_CONSTANT_ALU + (256 + noise) * 4 + 2);
            g_taaGrainFrame = g_frameIndex;
            g_device->pixelShaderFloatConstants[noise * 4 + 2] = 0;
            dirtyConstants.pixel |= 1ull << (noise / 4);
            g_psConstRestoreBlocks.push_back(noise / 4);
        }
        // Debug A/B: <debug dir>/ps_const, lines "<ps name substring> c<register>.<xyzw>=<value>" (e.g.
        // "rage_postfx/13 c212.x=0"), re-read every 30 frames: overrides pixel shader constants of
        // matching draws (restored for the next draw).
        if constexpr (Debug::kEnabled)
        {
            struct ConstOverride { std::string shader; uint32_t reg, component; float value; };
            static std::vector<ConstOverride> s_overrides;
            static uint32_t s_lastRead = ~0u;
            auto& s_restoreBlocks = g_psConstRestoreBlocks;
            if (g_frameIndex / 30 != s_lastRead)
            {
                s_lastRead = g_frameIndex / 30;
                s_overrides.clear();
                if (FILE* f = Debug::OpenLive("ps_const"))
                {
                    char name[128], comp;
                    unsigned reg;
                    float value;
                    while (fscanf(f, "%127s c%u.%c=%f", name, &reg, &comp, &value) == 4)
                    {
                        const char* comps = "xyzw";
                        if (const char* c = strchr(comps, comp); c != nullptr && reg < 256)
                            s_overrides.push_back({ name, reg, uint32_t(c - comps), value });
                    }
                    fclose(f);
                }
            }
            if (!s_overrides.empty() && ps != nullptr && ps->shaderCacheEntry != nullptr)
            {
                for (const auto& o : s_overrides)
                {
                    if (strstr(ps->shaderCacheEntry->filename, o.shader.c_str()) == nullptr)
                        continue;
                    uint32_t bits;
                    memcpy(&bits, &o.value, 4);
                    g_device->pixelShaderFloatConstants[o.reg * 4 + o.component] = ByteSwap(bits);
                    dirtyConstants.pixel |= 1ull << (o.reg / 4);
                    s_restoreBlocks.push_back(o.reg / 4);
                }
            }
        }
        // Device dirty flags: bit 63 is block 0.
        g_device->dirtyFlags[0] = g_device->dirtyFlags[0].get() | __builtin_bitreverse64(dirtyConstants.vertex);
        g_device->dirtyFlags[1] = g_device->dirtyFlags[1].get() | __builtin_bitreverse64(dirtyConstants.pixel);
        g_device->dirtyFlags[2] = g_device->dirtyFlags[2].get() | samplerDirty;

        // Flushed once, after the temporal-AA jitter below has patched c8-c11. Flushing here and
        // again after the jitter uploaded every scene draw's vertex constants twice (foliage is
        // thousands of those draws). Early outs flush on the way out so a skipped draw still
        // publishes the constants it copied.
        LocalRenderCommandQueue queue;
        const auto flushAndSubmit = [&]()
        {
            FlushRenderStateForMainThread(g_device, queue);
            queue.submit();
        };

        // Draw arguments (copied: the command runs later on the render thread).
        DrawArgs args{};
        args.barrierBefore = barrierBefore;
        args.profileVs = vs && vs->shaderCacheEntry ? vs->shaderCacheEntry->filename : "?";
        args.profilePs = nullPixelShader ? "null" : ps && ps->shaderCacheEntry ? ps->shaderCacheEntry->filename : "?";
        args.shadowFilter = g_shadowFiltering;
        args.shadowBias = g_shadowBias;
        args.shadowRotation = ShadowRotation();
        args.rasterScale = shadowRasterScale;
        args.primitiveType = info.primitiveType;
        args.vertexCount = info.count;
        args.streamCount = layout->streamCount;
        for (uint32_t i = 0; i < layout->streamCount; i++)
        {
            if (layout->streams[i].fetchConstant == kConstantFetch)
            {
                args.streams[i].data = layout->constantWords;
                args.streams[i].buffer = nullptr;
                args.streams[i].size = layout->constantCount * 16;
                args.streams[i].stride = 0;
                continue;
            }
            const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH + layout->streams[i].fetchConstant * 2);
            const uint32_t fetch1 = Reg(SHADER_CONSTANT_FETCH + layout->streams[i].fetchConstant * 2 + 1);
            const uint32_t address = fetch0 & 0x1FFFFFFC;
            const uint32_t size = fetch1 & 0x03FFFFFC; // size field (dwords) at bit 2
            if (size == 0 || size > 0xF00000)
            {
                ++g_skippedDraws;
                ++g_skipStream;
                watch.drop = DrawDrop::Stream;
                static uint32_t s_logged = 0;
                if (s_logged++ < 10)
                    LOGF_IMPL(Utility, "Xenos", "stream skipped: const {} address 0x{:08X} size 0x{:X}", layout->streams[i].fetchConstant, address, size);
                flushAndSubmit();
                return;
            }
            uint32_t dec3nOffsets[16];
            uint32_t dec3nCount = 0;
            for (uint32_t e = 0; e + 1 < layout->declaration->vertexElementCount && dec3nCount < 16; e++)
            {
                const auto& element = layout->declaration->vertexElements[e];
                if (uint32_t(element.type) == XENOS_DECLTYPE_DEC3N_AS_BYTE4N && element.stream == i)
                    dec3nOffsets[dec3nCount++] = element.offset;
            }

            static const bool s_noBufferCache = Debug::Get("XENOS_NO_BUFFER_CACHE") != nullptr;
            const uint32_t stride = layout->streams[i].stride;
            args.streams[i].size = size;
            args.streams[i].stride = stride;
            static const bool s_expandIndicesEnv = Debug::Get("XENOS_EXPAND_INDICES") != nullptr;
            RenderBuffer* cached = nullptr;
            if (size >= kCachedStreamMinSize && info.primitiveType != 8 && !s_noBufferCache && !s_expandIndicesEnv)
                cached = GetCachedVertexBuffer(address, size, stride, dec3nOffsets, dec3nCount);
            if (cached != nullptr)
            {
                args.streams[i].data = nullptr;
                args.streams[i].buffer = cached;
            }
            else
            {
                auto* data = reinterpret_cast<uint8_t*>(g_intermediaryUploadAllocator.allocate(g_memory.base + GpuCP::GpuToGuest(address), size));
                ConvertDec3N(data, size, stride, dec3nOffsets, dec3nCount);
                args.streams[i].data = data;
                args.streams[i].buffer = nullptr;
            }
        }

        static const bool s_expandIndicesForCache = Debug::Get("XENOS_EXPAND_INDICES") != nullptr;
        static const bool s_noIndexCache = Debug::Get("XENOS_NO_INDEX_CACHE") != nullptr;
        RenderBuffer* cachedIndex = nullptr;
        if (info.indexAddress != 0 && !s_expandIndicesForCache && !s_noIndexCache && info.primitiveType != 8 &&
            info.count * (info.index32 ? 4u : 2u) >= kCachedIndexMinSize)
            cachedIndex = GetCachedIndexBuffer(info.indexAddress, info.count, info.indexEndian, info.index32);
        if (cachedIndex != nullptr)
        {
            args.indexData = nullptr;
            args.indexBuffer = cachedIndex;
            args.indexSize = info.index32 ? 4 : 2;
        }
        else if (info.indexAddress != 0)
        {
            const uint32_t size = info.count * (info.index32 ? 4 : 2);
            uint8_t* indices = reinterpret_cast<uint8_t*>(g_intermediaryUploadAllocator.allocate(size));
            CopyIndices(indices, g_memory.base + GpuCP::GpuToGuest(info.indexAddress), info.count, info.indexEndian, info.index32);
            args.indexData = indices;
            args.indexSize = info.index32 ? 4 : 2;
        }

        // Debug: expand indexed draws into plain vertex streams (RELIBERTY_XENOS_EXPAND_INDICES).
        static const bool s_expandIndices = Debug::Get("XENOS_EXPAND_INDICES") != nullptr;
        if (s_expandIndices && args.indexSize != 0 && info.primitiveType != 8)
        {
            const int32_t base = int32_t(Reg(0x2102));
            bool ok = true;
            for (uint32_t i = 0; i < args.streamCount && ok; i++)
            {
                auto& stream = args.streams[i];
                const uint32_t stride = stream.stride;
                if (stride == 0)
                    continue; // constant inputs: the same for every vertex
                auto* out = reinterpret_cast<uint8_t*>(g_intermediaryUploadAllocator.allocate(info.count * stride));
                for (uint32_t v = 0; v < info.count; v++)
                {
                    const uint32_t index = (args.indexSize == 4 ? reinterpret_cast<const uint32_t*>(args.indexData)[v]
                        : reinterpret_cast<const uint16_t*>(args.indexData)[v]) + base;
                    if (size_t(index + 1) * stride > stream.size) { ok = false; break; }
                    memcpy(out + v * stride, reinterpret_cast<const uint8_t*>(stream.data) + size_t(index) * stride, stride);
                }
                stream.data = out;
                stream.size = info.count * stride;
            }
            if (ok)
            {
                args.indexData = nullptr;
                args.indexSize = 0;
            }
            else
            {
                static uint32_t s_bad = 0;
                if (s_bad++ < 5)
                    LOGF_IMPL(Utility, "Xenos", "index out of range in draw ({} indices)", info.count);
            }
        }

        args.baseVertex = int32_t(Reg(0x2102)); // VGT_INDX_OFFSET

        // Rectangle lists (fullscreen passes): 3 vertices per rectangle, the 4th is v1 + v2 - v0.
        // Expand on the CPU (float attributes are extrapolated, others copied from v2) and draw
        // two triangles per rectangle.
        if (info.primitiveType == 8)
        {
            if (info.indexAddress != 0 || info.count < 3)
            {
                ++g_skippedDraws;
                ++g_skipRect;
                watch.drop = DrawDrop::Rect;
                flushAndSubmit();
                return;
            }
            const uint32_t rects = info.count / 3;
            const uint32_t first = uint32_t(args.baseVertex);
            for (uint32_t i = 0; i < args.streamCount; i++)
            {
                auto& stream = args.streams[i];
                const uint32_t stride = stream.stride;
                if (layout->streams[i].fetchConstant == kConstantFetch)
                    continue;
                if (stride == 0 || size_t(first + rects * 3) * stride > stream.size)
                {
                    ++g_skippedDraws;
                    ++g_skipRect;
                    watch.drop = DrawDrop::Rect;
                    flushAndSubmit();
                    return;
                }
                auto* out = reinterpret_cast<uint8_t*>(g_intermediaryUploadAllocator.allocate(rects * 4 * stride));
                const auto* in = reinterpret_cast<const uint8_t*>(stream.data) + size_t(first) * stride;
                if (i == 0 && TraceFrame() && stride >= 12)
                {
                    auto f = [&](uint32_t v, uint32_t c) { uint32_t w; memcpy(&w, in + v * stride + c * 4, 4); return std::bit_cast<float>(ByteSwap(w)); };
                    LOGF_IMPL(Utility, "Xenos", "trace f{} rect list {} rects, stride {}: v0 ({:.4f} {:.4f} {:.4f}) v1 ({:.4f} {:.4f} {:.4f}) v2 ({:.4f} {:.4f} {:.4f})",
                        g_frameIndex, rects, stride, f(0, 0), f(0, 1), f(0, 2), f(1, 0), f(1, 1), f(1, 2), f(2, 0), f(2, 1), f(2, 2));
                }
                for (uint32_t r = 0; r < rects; r++)
                {
                    const uint8_t* v0 = in + (r * 3) * stride;
                    uint8_t* dst = out + (r * 4) * stride;
                    memcpy(dst, v0, stride * 3);
                    memcpy(dst + stride * 3, v0 + stride * 2, stride);
                    // Extrapolate float elements of this stream (big endian guest data).
                    for (uint32_t e = 0; e + 1 < layout->declaration->vertexElementCount; e++)
                    {
                        const auto& element = layout->declaration->vertexElements[e];
                        if (element.stream != i)
                            continue;
                        uint32_t components = 0;
                        switch (uint32_t(element.type))
                        {
                        case D3DDECLTYPE_FLOAT1: components = 1; break;
                        case D3DDECLTYPE_FLOAT2: components = 2; break;
                        case D3DDECLTYPE_FLOAT3: components = 3; break;
                        case D3DDECLTYPE_FLOAT4: components = 4; break;
                        }
                        for (uint32_t c = 0; c < components; c++)
                        {
                            const uint32_t offset = element.offset + c * 4;
                            if (offset + 4 > stride)
                                break;
                            auto load = [&](const uint8_t* v) { uint32_t w; memcpy(&w, v + offset, 4); return std::bit_cast<float>(ByteSwap(w)); };
                            const float value = load(v0 + stride) + load(v0 + stride * 2) - load(v0);
                            const uint32_t w = ByteSwap(std::bit_cast<uint32_t>(value));
                            memcpy(dst + stride * 3 + offset, &w, 4);
                        }
                    }
                }
                stream.data = out;
                stream.size = rects * 4 * stride;
            }
            auto* indices = reinterpret_cast<uint16_t*>(g_intermediaryUploadAllocator.allocate(uint32_t(rects * 6 * sizeof(uint16_t))));
            for (uint32_t r = 0; r < rects; r++)
            {
                const uint16_t b = uint16_t(r * 4);
                const uint16_t tri[6] = { b, uint16_t(b + 1), uint16_t(b + 2), uint16_t(b + 2), uint16_t(b + 1), uint16_t(b + 3) };
                memcpy(indices + r * 6, tri, sizeof(tri));
            }
            args.indexData = indices;
            args.indexSize = 2;
            args.vertexCount = rects * 6;
            args.primitiveType = D3DPT_TRIANGLELIST;
            args.baseVertex = 0;
        }

        // Depth/stencil.
        static const bool s_noStencil = Debug::Get("XENOS_NO_STENCIL") != nullptr;
        args.stencilEnable = (depthControl & 1) && !s_noStencil;
        args.zEnable = (depthControl >> 1) & 1;
        args.zWriteEnable = (depthControl >> 2) & 1;
        args.zFunc = ConvertCompare(depthControl >> 4);
        // Tree crown cards are drawn into an 80-wide target and tested GREATER_EQUAL against
        // a far-plane clear of 0, but that test still rejects every fragment, so the texture
        // the sun map samples stays black. The cards are one layer of leaves; skipping the
        // test is what puts the crown into the shadow.
        if ((Reg(RB_SURFACE_INFO) & 0x3FFF) == 80 && psContainer != nullptr)
        {
            GuestShader* treePs = GetShader(psContainer, ResourceType::PixelShader);
            if (treePs != nullptr && treePs->shaderCacheEntry != nullptr &&
                std::strstr(treePs->shaderCacheEntry->filename, "gta_trees") != nullptr)
                args.zEnable = false;
        }
        static const bool s_noDepthTest = Debug::Get("XENOS_NO_DEPTH_TEST") != nullptr;
        if (s_noDepthTest)
            args.zFunc = RenderComparisonFunction::ALWAYS;
        args.stencilTwoSided = (depthControl >> 7) & 1;
        args.stencilFunc = ConvertCompare(depthControl >> 8);
        args.stencilFail = ConvertStencil(depthControl >> 11);
        args.stencilPass = ConvertStencil(depthControl >> 14);
        args.stencilZFail = ConvertStencil(depthControl >> 17);
        args.stencilFuncCCW = ConvertCompare(depthControl >> 20);
        args.stencilFailCCW = ConvertStencil(depthControl >> 23);
        args.stencilPassCCW = ConvertStencil(depthControl >> 26);
        args.stencilZFailCCW = ConvertStencil(depthControl >> 29);
        {
            // RB_STENCILREFMASK (0x210D) applies to front faces, RB_STENCILREFMASK_BF (0x210C) to back
            // faces of two-sided stencil (as in Xenia). RELIBERTY_XENOS_STENCIL_REF=back: 0x210C for
            // everything, the old behavior (G-buffer material IDs are lost, lighting looks the same).
            static const bool s_backRefs = [] {
                const char* mode = Debug::Get("XENOS_STENCIL_REF");
                return mode != nullptr && strcmp(mode, "back") == 0;
            }();
            const uint32_t front = s_backRefs ? Reg(RB_STENCILREFMASK_BF) : Reg(RB_STENCILREFMASK);
            const uint32_t back = (s_backRefs || args.stencilTwoSided) ? Reg(RB_STENCILREFMASK_BF) : front;
            args.stencilRef = front & 0xFF;
            args.stencilMask = (front >> 8) & 0xFF;
            args.stencilWriteMask = (front >> 16) & 0xFF;
            args.stencilRefBack = back & 0xFF;
            args.stencilMaskBack = (back >> 8) & 0xFF;
            args.stencilWriteMaskBack = (back >> 16) & 0xFF;
        }

        // Blending (Xenos has no enable bit: ONE/ZERO/ADD is "off").
        const uint32_t blend = Reg(RB_BLENDCONTROL0);
        args.srcBlend = ConvertBlend(blend & 0x1F);
        args.blendOp = ConvertBlendOp((blend >> 5) & 7);
        args.destBlend = ConvertBlend((blend >> 8) & 0x1F);
        args.srcBlendAlpha = ConvertBlend((blend >> 16) & 0x1F);
        args.blendOpAlpha = ConvertBlendOp((blend >> 21) & 7);
        args.destBlendAlpha = ConvertBlend((blend >> 24) & 0x1F);
        args.alphaBlendEnable = (blend & 0x1FFF1FFF) != 0x00010001 && !g_debug;
        const uint32_t colorMask = depthOnly ? 0 : Reg(RB_COLOR_MASK);
        args.colorWriteEnable = colorMask & 0xF;
        bool alphaToMask = false; // RB_COLORCONTROL bit 4 (temporal AA dithers it, see the jitter)
        {
            // RB_COLORCONTROL: bits 0-2 alpha func, bit 3 alpha test enable, bit 4 alpha-to-mask.
            // The host shader can only do "alpha >= ref" (clip), which covers GREATER/GEQUAL, what
            // games use for cut-outs. Alpha-to-mask (foliage, fences, and GTA IV's fade of buildings
            // and roads: globalScalars.x times the texture and vertex alpha) has no MSAA here.
            // A hard test at 0.5 cut a fading surface to nothing until the fade crossed 0.5, then to
            // patches (issue #34). Fading draws (see below) get an ordered 4x4 dither instead: the
            // threshold -1 makes the shader cover that share of its pixels (XenosRecomp), so every
            // G-buffer target, depth and stencil fade together, as with the 360's sample coverage.
            // The pattern is on the host pixel grid: on the guest grid it was 3x3 blocks at 3x, dots
            // on far roads that temporal AA could not average (issue #54). Blending RT0 instead
            // (#54) left normals, specular and depth at full strength over the whole draw, so a
            // fading building was lit as if complete over a dark albedo until the fade ended (#56).
            // Opaque cut-outs keep the hard 0.5 test: dithering them punched holes in sheer curtains.
            // RELIBERTY_XENOS_A2M_THRESHOLD restores the hard test for every draw; the live file
            // taa_a2m_dither the old guest-grid dither (opaque cut-outs too).
            static const bool s_noAlphaTest = Debug::Get("XENOS_NO_ALPHA_TEST") != nullptr;
            static const bool s_a2mThreshold = Debug::Get("XENOS_A2M_THRESHOLD") != nullptr;
            const uint32_t colorControl = Reg(RB_COLORCONTROL);
            const uint32_t func = colorControl & 7;
            args.alphaTest = false;
            args.alphaRef = 0.0f;
            if (s_noAlphaTest)
                ;
            else if ((colorControl & 8) && func != 7)
            {
                args.alphaTest = true;
                args.alphaRef = func == 0 ? 2.0f : RegF(RB_ALPHA_REF); // NEVER: discard all
            }
            else if (colorControl & 0x10)
            {
                // Only while the object fades (globalScalars.x, PS c39.x, below 1).
                const auto* alu = reinterpret_cast<const uint32_t*>(g_memory.base + 0x7FC80000 + SHADER_CONSTANT_ALU * 4);
                const float fade = std::bit_cast<float>(ByteSwap(alu[(256 + 39) * 4]));
                args.alphaTest = true;
                alphaToMask = !s_a2mThreshold;
                // -1: dither on the host grid; -33: on the guest grid (dev, taa_a2m_dither).
                args.alphaRef = !s_a2mThreshold && fade < 0.999f ? (g_taaDitherOpaqueA2M ? -33.0f : -1.0f) : 0.5f;
            }
        }
        // MRT: targets 1-3 are bound up to the last one with a non-zero write mask; the ones before
        // it are bound too, with their (possibly zero) mask. GTA IV's AA edge pass
        // (deferred_lighting/62, PS_AAMergeFragments) writes only RT2 alpha (mask 0x800); stopping
        // at the masked RT1 dropped it, so every car and character kept gb2.w = 1 ("AA fragment")
        // and the deferred reflection/ambient passes treated them as edges: flat car paint.
        // RELIBERTY_XENOS_CONTIGUOUS_MRT restores the old rule (A/B).
        static const bool s_noMrt = Debug::Get("XENOS_NO_MRT") != nullptr;
        static const bool s_contiguousMrt = Debug::Get("XENOS_CONTIGUOUS_MRT") != nullptr;
        uint32_t extraCount = 0;
        for (uint32_t i = 0; i < 3; i++)
        {
            const uint32_t mask = (colorMask >> (4 * (i + 1))) & 0xF;
            if (s_contiguousMrt && mask == 0)
                break;
            if (mask != 0)
                extraCount = i + 1;
        }
        for (uint32_t i = 0; i < extraCount && !s_noMrt; i++)
        {
            const uint8_t mask = uint8_t((colorMask >> (4 * (i + 1))) & 0xF);
            args.extraTargets[i] = GetColorSurface(i + 1);
            args.extraWriteMasks[i] = mask;
            // RB_BLENDCONTROL1..3 (0x2209-0x220B): each MRT target has its own blend.
            static const bool s_sharedBlend = Debug::Get("XENOS_SHARED_BLEND") != nullptr;
            args.extraBlend[i] = (s_sharedBlend || g_debug) ? 0 : (Reg(0x2209 + i) | 0x80000000u);
        }

        // 7e3 render targets (k_2_10_10_10_FLOAT(_AS_16_16_16_16)) hold [0, 31.875]; the host keeps
        // them as RGBA16F. Like the EDRAM (and Xenia's ROV path), a written color is clamped to that
        // range, but with blending only the fixed-point alpha is clamped before the blend: RGB stays
        // signed, so passes that output negative light subtract (GTA IV's volume lights add the
        // back faces and subtract the front faces). The blended result is clamped on resolve.
        args.unsignedFloatTargets = 0;
        args.unsignedFloatBlendTargets = 0;
        {
            static constexpr uint32_t infoRegisters[4] = { RB_COLOR_INFO, 0x2003, 0x2004, 0x2005 };
            // RB_COLOR_INFO bits 20-25: signed exponent bias, the pixel shader's color output is
            // scaled by 2^bias before blending and the store (GTA IV draws its lights at -1, i.e.
            // half, into the 7e3 light buffer). RELIBERTY_XENOS_NO_COLOR_EXP_BIAS ignores it.
            static const bool s_noColorExpBias = Debug::Get("XENOS_NO_COLOR_EXP_BIAS") != nullptr;
            for (uint32_t i = 0; i < 4; i++)
            {
                const int32_t bias = int32_t(Reg(infoRegisters[i]) << 6) >> 26;
                args.colorExpBias[i] = s_noColorExpBias ? 1.0f : std::ldexp(1.0f, bias);
            }
            for (uint32_t i = 0; i < 4; i++)
            {
                const uint32_t format = (Reg(infoRegisters[i]) >> 16) & 0xF;
                if (format != 3 && format != 12)
                    continue;
                bool blending = args.alphaBlendEnable;
                if (i > 0 && args.extraBlend[i - 1] != 0)
                    blending = (args.extraBlend[i - 1] & 0x1FFF1FFF) != 0x00010001;
                if (blending && !g_clampBlendSource)
                    args.unsignedFloatBlendTargets |= 1u << i;
                else
                    args.unsignedFloatTargets |= 1u << i;
            }
        }

        // Culling. Xenos: bit 0 cull front, bit 1 cull back, bit 2 front face is clockwise.
        const uint32_t mode = Reg(PA_SU_SC_MODE_CNTL);
        args.cullMode = (mode & 1) ? RenderCullMode::FRONT : ((mode & 2) ? RenderCullMode::BACK : RenderCullMode::NONE);
        args.frontFace = (mode & 4) ? RenderFrontFace::CLOCKWISE : RenderFrontFace::COUNTER_CLOCKWISE;
        // PA_CL_CLIP_CNTL: bit 16 CLIP_DISABLE, bits 26/27 near/far Z clip disable.
        static const bool s_noDepthClamp = Debug::Get("XENOS_NO_DEPTH_CLAMP") != nullptr;
        args.depthClamp = !s_noDepthClamp && (Reg(PA_CL_CLIP_CNTL) & ((1u << 16) | (1u << 26) | (1u << 27))) != 0;
        // User clip planes: bits 0-5 UCP_ENA_n (ignored with CLIP_DISABLE), planes PA_CL_UCP_n in clip
        // space. GTA IV renders mirror reflections with plane 0 (the mirror's plane, so the wall
        // behind the mirror is cut away, issue #28); the shaders support one plane.
        static const bool s_noClipPlanes = Debug::Get("XENOS_NO_CLIP_PLANES") != nullptr;
        const uint32_t clipControl = Reg(PA_CL_CLIP_CNTL);
        const uint32_t clipPlanes = (clipControl & (1u << 16)) != 0 || s_noClipPlanes ? 0u : (clipControl & 0x3F);
        args.clipPlaneEnabled = (clipPlanes & 1) != 0;
        for (uint32_t i = 0; i < 4; i++)
            args.clipPlane[i] = RegF(PA_CL_UCP_0_X + i);
        if ((clipPlanes & ~1u) != 0)
        {
            static uint32_t s_logged = 0;
            if (s_logged++ < 5)
                LOGF_IMPL(Utility, "Xenos", "user clip planes 0x{:02X} enabled, only plane 0 is emulated", clipPlanes);
        }
        static const bool s_noCull = Debug::Get("XENOS_NO_CULL") != nullptr;
        if (s_noCull)
            args.cullMode = RenderCullMode::NONE;

        // Viewport in screen space; the window offset only places predicated tiles in EDRAM.
        const float xScale = RegF(PA_CL_VPORT_XSCALE), xOffset = RegF(PA_CL_VPORT_XOFFSET);
        const float yScale = RegF(PA_CL_VPORT_YSCALE), yOffset = RegF(PA_CL_VPORT_YOFFSET);
        const float zScale = RegF(PA_CL_VPORT_ZSCALE), zOffset = RegF(PA_CL_VPORT_ZOFFSET);
        const uint32_t vte = Reg(PA_CL_VTE_CNTL);
        if ((vte & 0x3F) != 0)
        {
            args.viewport.x = xOffset - std::fabs(xScale);
            args.viewport.y = yOffset - std::fabs(yScale);
            args.viewport.width = 2.0f * std::fabs(xScale);
            args.viewport.height = 2.0f * std::fabs(yScale);
            args.viewport.minDepth = zOffset;
            args.viewport.maxDepth = zOffset + zScale;
        }
        else
        {
            const uint32_t pitch = Reg(RB_SURFACE_INFO) & 0x3FFF;
            args.viewport = RenderViewport(0.0f, 0.0f, float(pitch), float(SurfaceHeight(pitch)));
        }

        // Temporal AA (issue #47): jitter the camera view-projection of this draw, and remember the
        // matrix with the depth surface it wrote for the composite's reprojection. gWorldViewProj
        // lives at c8-c11 (block 2), and no other constant is ever placed there (checked in every
        // shader's constant table); clip = p.x*rows[0] + p.y*rows[1] + p.z*rows[2] + rows[3], and
        // shifting clip.x by j*w is rows[r][0] += j * rows[r][3] for every row.
        // What is jittered: every 3D draw into the scene's depth surface (the one whose record fed
        // the last accumulated composite) before this frame's composite, while the composite is
        // being accumulated (it was last frame). Depth-writing or not: decals, emissive layers
        // (screens, lamps), glass and hair sit on jittered surfaces and depth-test against them;
        // left unjittered they were misplaced by up to half a pixel against their surface every
        // frame (the census of the debug views found them). Nothing after the composite
        // (3D markers, HUD) and nothing in frames without one (menus, loading) is jittered: it is
        // never accumulated. Only depth-writing draws record their matrix.
        // Exclusions, found the hard way (the loading art and HUD warped through the Halton
        // pattern when they were not):
        // - Dense matrices only: 2D blit shaders (gta_im: the HUD, the phone, the loading spinner
        //   and art) reuse the gWorldViewProj slot as a diagonal pixel->NDC scale in c8-c10 plus
        //   the offset in c11, e.g. c8=(0.0015625, 0, 0, 0), c11=(-1, 1, 0, 1). Such a quad is never
        //   accumulated, so any jitter would shimmer through the Halton pattern (the first,
        //   transposed jitter formula even stretched it by +-50 %). A real world-view-projection
        //   is dense (the world and view parts mix the axes); anything with all cross terms zero
        //   is a blit.
        // Mirror draws (user clip plane 0) use their own camera.
        bool taaJittered = false;
        if (g_overlayBiasOverride >= 0 && !args.zWriteEnable && args.zEnable &&
            (args.zFunc == RenderComparisonFunction::GREATER_EQUAL || args.zFunc == RenderComparisonFunction::GREATER))
        {
            args.depthBias = g_overlayBiasOverride;
            args.slopeScaledDepthBias = g_overlaySlopeOverride;
        }
        if (g_temporalAA && vs != nullptr && vs->shaderCacheEntry != nullptr &&
            (vs->shaderCacheEntry->specConstantsMask & SHADER_TRAIT_WORLD_VIEW_PROJ) != 0 &&
            xScale != 0.0f && yScale != 0.0f && zScale != 0.0f &&
            !args.clipPlaneEnabled && (args.zWriteEnable || args.zEnable))
        {
            if (GuestSurface* depthSurface = GetDepthSurface(); depthSurface != nullptr)
            {
                TaaView view = {};
                const uint32_t* block = aluConstants + 2 * 16; // c8-c11, big endian words
                for (uint32_t r = 0; r < 4; r++)
                    for (uint32_t k = 0; k < 4; k++)
                        view.rows[r][k] = std::bit_cast<float>(ByteSwap(block[r * 4 + k]));
                const float crossTerms = std::fabs(view.rows[0][1]) + std::fabs(view.rows[0][2]) +
                    std::fabs(view.rows[1][0]) + std::fabs(view.rows[1][2]) +
                    std::fabs(view.rows[2][0]) + std::fabs(view.rows[2][1]);
                bool jitter = depthSurface == g_taaSceneDepth && g_taaLastFrame + 1 == g_frameIndex;
                for (const auto& pattern : g_taaNoJitter)
                    if (strstr(vs->shaderCacheEntry->filename, pattern.c_str()) != nullptr ||
                        (ps != nullptr && ps->shaderCacheEntry != nullptr && strstr(ps->shaderCacheEntry->filename, pattern.c_str()) != nullptr))
                        jitter = false;
                if (crossTerms != 0.0f && jitter)
                {
                    // +- 1 / 2 host texel, in guest pixels: the render pixels are scale times
                    // smaller than the guest's, so the jitter stays within one rendered pixel.
                    const uint32_t phase = TaaPhase();
                    const float jitterX = (RadicalInverse(phase + 1, 2) - 0.5f) * g_taaJitterScale / ResolutionScale();
                    const float jitterY = (RadicalInverse(phase + 1, 3) - 0.5f) * g_taaJitterScale / ResolutionScale();
                    // Guest pixels to NDC: one guest pixel is 1 / xScale (the viewport spans 2 * xScale).
                    const float ndcJitterX = jitterX / xScale;
                    const float ndcJitterY = jitterY / yScale;

                    // Row-vector convention: clip.x and clip.y are the first two columns and w the
                    // last, so clip.x += j * w is column 0 += j * column 3 in every row (rows[0] +=
                    // j * rows[3] was the column-vector formula: it added p.x * j * translation, an
                    // object-space-sized error - the floor near the camera swung by up to 40
                    // pixels through the Halton cycle).
                    float jittered[4][4];
                    memcpy(jittered, view.rows, sizeof(jittered));
                    for (uint32_t r = 0; r < 4; r++)
                    {
                        jittered[r][0] += ndcJitterX * jittered[r][3];
                        jittered[r][1] += ndcJitterY * jittered[r][3];
                    }
                    // The flush below is the draw's only one, so this is what the GPU gets. Same
                    // matrix and same phase as the previous draw: leave the uploaded block alone.
                    uint32_t jitteredWords[16];
                    for (uint32_t r = 0; r < 4; r++)
                        for (uint32_t k = 0; k < 4; k++)
                            jitteredWords[r * 4 + k] = ByteSwap(std::bit_cast<uint32_t>(jittered[r][k]));
                    if (memcmp(&g_device->vertexShaderFloatConstants[2 * 16], jitteredWords, sizeof(jitteredWords)) != 0)
                    {
                        memcpy(&g_device->vertexShaderFloatConstants[2 * 16], jitteredWords, sizeof(jitteredWords));
                        g_device->dirtyFlags[0] = g_device->dirtyFlags[0].get() | __builtin_bitreverse64(1ull << 2);
                    }
                    taaJittered = true;
                    // Screen shift in guest pixels: NDC x maps by xScale, NDC y by yScale (negative,
                    // y down), so both come out as jitterX / jitterY.
                    g_taaJitterFrame = g_frameIndex;
                    g_taaFrameJitter[0] = jitterX;
                    g_taaFrameJitter[1] = jitterY;

                    // Alpha-to-mask of a fading object: the ordered dither, rotated with the phase
                    // (-1 - k, see XenosRecomp), so over the 8 phases the accumulated coverage is the
                    // fade. Opaque cut-outs keep the hard 0.5 test (dev file taa_a2m_dither dithers
                    // them too, on the guest grid): dithering them turned the sheer curtains of the
                    // South Bohan apartment see-through.
                    if (alphaToMask && (args.alphaRef < 0.0f || g_taaDitherOpaqueA2M))
                        args.alphaRef = (g_taaDitherOpaqueA2M ? -33.0f : -1.0f) - float((phase * 2) & 15);
                }
                if (crossTerms != 0.0f && args.zWriteEnable)
                {
                    // The composite's slot 1 resolves from this depth surface. The record keeps the
                    // unjittered matrix: reprojecting with it keeps the history on the unjittered
                    // grid, so the accumulation converges to the centred image instead of
                    // following (and resampling) each frame's offset.
                    view.xScale = xScale; view.xOffset = xOffset;
                    view.yScale = yScale; view.yOffset = yOffset;
                    view.zScale = zScale; view.zOffset = zOffset;
                    view.shader = vs->shaderCacheEntry->filename;
                    view.surface = depthSurface;
                    // gWorldViewProj carries the drawn object's world matrix, and the last
                    // depth-writing draw before the resolve is whatever the game drew last: when
                    // that was a moving car or a character, the whole frame reprojected with its
                    // motion. gWorld (c0-c3, set together with it) takes it back out: the view-
                    // projection is gWorld^-1 * gWorldViewProj, the same for every draw of the
                    // frame (they agree to ~2e-7). One inverse per depth surface per frame: a
                    // tree is a draw, and the double inverse was on every one of them. The debug
                    // view still checks every draw (the spread log). The viewport is the last
                    // draw's; the matrix stays the first successful one.
                    auto recorded = g_taaViews.find(depthSurface);
                    if (g_taaDebugView == 0 && recorded != g_taaViews.end())
                    {
                        recorded->second.xScale = view.xScale;
                        recorded->second.xOffset = view.xOffset;
                        recorded->second.yScale = view.yScale;
                        recorded->second.yOffset = view.yOffset;
                        recorded->second.zScale = view.zScale;
                        recorded->second.zOffset = view.zOffset;
                        recorded->second.shader = view.shader;
                    }
                    else if (TaaViewProjection(aluConstants, view))
                        g_taaViews[depthSurface] = view;
                }
            }
        }

        // Block 2 keeps its jittered values on the device until the game rewrites it; a following
        // draw that must not be jittered gets the guest's back. One flush for the draw, jitter
        // included (a second flush here uploaded every scene draw's constants twice).
        if (!taaJittered && g_taaConstantsJittered &&
            memcmp(&g_device->vertexShaderFloatConstants[2 * 16], aluConstants + 2 * 16, 64) != 0)
        {
            memcpy(&g_device->vertexShaderFloatConstants[2 * 16], aluConstants + 2 * 16, 64);
            g_device->dirtyFlags[0] = g_device->dirtyFlags[0].get() | __builtin_bitreverse64(1ull << 2);
        }
        g_taaConstantsJittered = taaJittered;
        FlushRenderStateForMainThread(g_device, queue);

        if (g_temporalAA && g_taaDebugView != 0 && !taaJittered && args.zEnable && g_taaLastFrame != g_frameIndex &&
            vs != nullptr && vs->shaderCacheEntry != nullptr && GetDepthSurface() != nullptr)
        {
            const bool trait = (vs->shaderCacheEntry->specConstantsMask & SHADER_TRAIT_WORLD_VIEW_PROJ) != 0;
            const char* reason = !trait ? "no-wvp" : args.clipPlaneEnabled ? "clip-plane" : !args.zWriteEnable ? "no-zwrite" : "sparse";
            g_taaUnjittered[std::string(reason) + (GetDepthSurface() == g_taaSceneDepth ? " scene-depth " : " other-depth ") + vs->shaderCacheEntry->filename +
                (ps != nullptr && ps->shaderCacheEntry != nullptr ? std::string(" / ") + ps->shaderCacheEntry->filename : std::string())]++;
        }

        const uint32_t windowOffset = Reg(PA_SC_WINDOW_OFFSET);
        const int32_t offsetX = int32_t(windowOffset << 17) >> 17;
        const int32_t offsetY = int32_t((windowOffset >> 16) << 17) >> 17;
        const uint32_t tl = Reg(PA_SC_WINDOW_SCISSOR_TL), br = Reg(PA_SC_WINDOW_SCISSOR_BR);
        // The window scissor is in screen space; the hardware applies the window offset (which
        // places predicated tiles in EDRAM) to it and to the vertices afterwards. Host surfaces are
        // full size, so both are used as-is.
        (void)offsetX;
        (void)offsetY;
        args.scissor.left = int32_t(tl & 0x7FFF);
        args.scissor.top = int32_t((tl >> 16) & 0x7FFF);
        args.scissor.right = int32_t(br & 0x7FFF);
        args.scissor.bottom = int32_t((br >> 16) & 0x7FFF);
        if (g_tileWiden)
            args.scissor = g_tileUnion;

        static uint32_t s_sceneLogged = 0;
        const bool sceneDraw = (Reg(RB_SURFACE_INFO) & 0x30000) != 0 && info.count > 100;
        if (g_debug && sceneDraw && s_sceneLogged < 40)
        {
            ++s_sceneLogged;
            const auto* c = reinterpret_cast<const uint32_t*>(g_memory.base + 0x7FC80000 + SHADER_CONSTANT_ALU * 4);
            std::string constants;
            for (uint32_t i = 0; i < 16 * 4; i++)
                constants += fmt::format("{}{:.3g}", (i % 4) == 0 ? (i ? "] [" : "[") : " ", std::bit_cast<float>(ByteSwap(c[i])));
            // Clip-space bounds of all vertices under c8..c11 (the usual gWorldViewProj slot).
            if (args.streamCount > 0 && args.streams[0].stride >= 12 && args.streams[0].data != nullptr)
            {
                auto C = [&](uint32_t r, uint32_t k) { return std::bit_cast<float>(ByteSwap(c[r * 4 + k])); };
                float minX = 1e30f, maxX = -1e30f, minY = 1e30f, maxY = -1e30f, minW = 1e30f, maxW = -1e30f;
                uint32_t inside = 0;
                const auto* v = reinterpret_cast<const uint8_t*>(args.streams[0].data);
                const uint32_t n = args.streams[0].size / args.streams[0].stride;
                for (uint32_t i = 0; i < n; i++)
                {
                    float p[3];
                    for (uint32_t k = 0; k < 3; k++)
                    {
                        uint32_t w;
                        memcpy(&w, v + size_t(i) * args.streams[0].stride + k * 4, 4);
                        p[k] = std::bit_cast<float>(ByteSwap(w));
                    }
                    float o[4];
                    for (uint32_t k = 0; k < 4; k++)
                        o[k] = p[0] * C(8, k) + p[1] * C(9, k) + p[2] * C(10, k) + C(11, k);
                    if (o[3] != 0.0f)
                    {
                        minX = std::min(minX, o[0] / o[3]); maxX = std::max(maxX, o[0] / o[3]);
                        minY = std::min(minY, o[1] / o[3]); maxY = std::max(maxY, o[1] / o[3]);
                    }
                    minW = std::min(minW, o[3]); maxW = std::max(maxW, o[3]);
                    if (o[3] > 0.0f && std::fabs(o[0]) <= o[3] && std::fabs(o[1]) <= o[3] && o[2] >= 0.0f && o[2] <= o[3])
                        ++inside;
                }
                LOGF_IMPL(Utility, "Xenos", "scene draw clip bounds: x [{:.2f}, {:.2f}] y [{:.2f}, {:.2f}] w [{:.2f}, {:.2f}] over {} vertices, {} inside the view volume",
                    minX, maxX, minY, maxY, minW, maxW, n, inside);
            }
            LOGF_IMPL(Utility, "Xenos", "scene draw: index32 {} endian {} first indices {} {} {} VS c0-c15 {}]",
                info.index32, info.indexEndian,
                args.indexData ? reinterpret_cast<const uint16_t*>(args.indexData)[0] : 0,
                args.indexData ? reinterpret_cast<const uint16_t*>(args.indexData)[1] : 0,
                args.indexData ? reinterpret_cast<const uint16_t*>(args.indexData)[2] : 0, constants);
        }
        if (g_debug && (g_draws < 6 || (sceneDraw && s_sceneLogged <= 4 && s_sceneLogged > 0)))
        {
            if (sceneDraw) s_sceneLogged += 0;
            std::string streams;
            for (uint32_t i = 0; i < args.streamCount; i++)
            {
                if (args.streams[i].data == nullptr)
                    continue;
                const float* v = reinterpret_cast<const float*>(args.streams[i].data);
                const uint32_t* w = reinterpret_cast<const uint32_t*>(args.streams[i].data);
                streams += fmt::format(" [stream {} const {} stride {} size {} first dwords {:08X} {:08X} {:08X} {:08X} ({} {} {})]", i,
                    layout->streams[i].fetchConstant, args.streams[i].stride, args.streams[i].size,
                    ByteSwap(w[0]), ByteSwap(w[1]), ByteSwap(w[2]), ByteSwap(w[3]),
                    std::bit_cast<float>(ByteSwap(w[0])), std::bit_cast<float>(ByteSwap(w[1])), std::bit_cast<float>(ByteSwap(w[2])));
                (void)v;
            }
            LOGF_IMPL(Utility, "Xenos", "draw #{}: prim {} count {} indexed {} vp ({} {} {} {} z {} {}) scissor ({} {} {} {}) decl elements {}{}",
                g_draws.load(), args.primitiveType, args.vertexCount, args.indexSize, args.viewport.x, args.viewport.y, args.viewport.width,
                args.viewport.height, args.viewport.minDepth, args.viewport.maxDepth, args.scissor.left, args.scissor.top, args.scissor.right,
                args.scissor.bottom, layout->declaration->vertexElementCount, streams);
            for (uint32_t i = 0; i < layout->declaration->vertexElementCount; i++)
            {
                const auto& e = layout->declaration->vertexElements[i];
                LOGF_IMPL(Utility, "Xenos", "   element stream {} offset {} type 0x{:X} usage {} index {}", uint32_t(e.stream), uint32_t(e.offset), uint32_t(e.type), e.usage, e.usageIndex);
            }
        }

        {
            // RELIBERTY_XENOS_HALF_PIXEL: vtxcntl (default, as Xenia: half a pixel of the viewport while
            // PA_SU_VTX_CNTL.pix_center is 0, the D3D9 convention; none for 1, the OpenGL one) |
            // viewport (always) | framebuffer (old: from the framebuffer size) | none.
            static const int s_halfPixelMode = [] {
                const char* v = Debug::Get("XENOS_HALF_PIXEL");
                if (v == nullptr || strcmp(v, "vtxcntl") == 0) return 2;
                if (strcmp(v, "viewport") == 0) return 0;
                if (strcmp(v, "framebuffer") == 0) return 1;
                return 3;
            }();
            args.halfPixelFromFramebuffer = s_halfPixelMode == 1;
            const bool apply = s_halfPixelMode == 0 || (s_halfPixelMode == 2 && (Reg(PA_SU_VTX_CNTL) & 1) == 0);
            args.halfPixelX = apply && args.viewport.width > 0.0f ? 1.0f / args.viewport.width : 0.0f;
            args.halfPixelY = apply && args.viewport.height > 0.0f ? -1.0f / args.viewport.height : 0.0f;

            // Sun shadow map geometry (the sector markings and the casters, depth-only draws once the
            // frame's first sector has started) is offset by half a guest pixel, so the caster depth
            // lands where the guest rasterises it. The conversion pass (shadowsmartblit/10) divides
            // each texel's depth by a warp factor computed from the texel's own position; with the
            // usual half-host-pixel offset the depth sat (scale - 1) / 2 host pixels away from that
            // position, a +-0.1-0.4 % error whose sign flips across the sector diagonals, and at 3x
            // receivers on one side of a straight line through the followed car shadowed themselves
            // (issue #3). The first host row/column the larger offset leaves uncovered is at the
            // map's border, which receivers never use. RELIBERTY_XENOS_SHADOW_HOST_HALF_PIXEL=1:
            // the old offset (A/B).
            static const bool s_shadowHostHalfPixel = Debug::Get("XENOS_SHADOW_HOST_HALF_PIXEL") != nullptr;
            // The colour-mode casters (zero colour mask, issue #48) are the same geometry.
            const bool sunShadowGeometry = shadowMapGeometry || (sunShadowDraw && g_sunShadowPass == SunShadowPass::Casters);
            args.guestHalfPixel = sunShadowGeometry && !s_shadowHostHalfPixel && args.viewport.width > 0.0f && args.viewport.width == args.viewport.height;

            // The interpolant shift (g_InterpolantShift, ProcDraw) is for passes that read resolves
            // with screen-mapped coordinates. Anywhere else it moves the texture coordinates against
            // the rasterised edges: at 3x the first host column/row of a quad samples one host pixel
            // before its edge. The radar map tiles (gta_im, 512x512, wrap addressing, coordinates
            // inset by half a texel) then filtered in the tile's opposite edge: lines along every
            // tile edge in the minimap and Pause > Map (issue #12). Draws that sample no resolve
            // keep their interpolants. RELIBERTY_XENOS_INTERPOLANT_SHIFT_ALL=1: every draw (A/B).
            static const bool s_interpolantShiftAll = Debug::Get("XENOS_INTERPOLANT_SHIFT_ALL") != nullptr;
            args.interpolantShift = s_interpolantShiftAll || PixelShaderSamplesResolve(psContainer);
        }
        // The final composites: what the edge anti-aliasing feeds below, and where temporal AA
        // accumulates.
        const int32_t postFx = PostFxShader(ps);
        if ((postFx == 20 || postFx == 21 || postFx == 24 || postFx == 25) && uintptr_t(g_boundTextures[0]) > 1 &&
            RenderFormatIsDepth(g_boundTextures[0]->format))
        {
            g_postFxDepth = g_boundTextures[0];
            g_postFxDepthFrame = g_frameIndex;
        }
        const FinalComposite composite = GetFinalComposite(postFx);
        GuestTexture* const compositeDepth = !composite.valid ? nullptr : composite.depthSlot >= 0 ? g_boundTextures[composite.depthSlot] :
            g_postFxDepthFrame == g_frameIndex ? g_postFxDepth : nullptr;
        // Edge anti-aliasing: the composites blend each pixel flagged in
        // G-buffer 2 alpha (slot 0) with an HDR tap 0.5-1.5 texels away on the flagged
        // side. Write the flags from the scene depth first (EdgeCodesArgs), and keep the taps
        // in host texels: scaled by the resolution scale they reached 4.5 host pixels at 4K.
        // RELIBERTY_XENOS_EDGE_THRESHOLD=<x>: the second difference of 1 / z that counts as an
        // edge, relative to 1 / z (default 0.05). GTA IV's depth is reversed (far = 0);
        // RELIBERTY_XENOS_EDGE_STANDARD_DEPTH=1 assumes far = 1.
        if (g_edgeAntiAliasing && composite.valid && composite.colorSlot >= 0)
        {
            static const uint32_t s_flags = [] {
                const char* threshold = Debug::Get("XENOS_EDGE_THRESHOLD");
                const float value = threshold != nullptr ? float(atof(threshold)) : 0.05f;
                return uint32_t(std::clamp(value, 0.0f, 0.99f) * 65536.0f) |
                    (Debug::Get("XENOS_EDGE_STANDARD_DEPTH") == nullptr ? 0x80000000u : 0u);
            }();
            GuestTexture* target = g_boundTextures[0];
            GuestTexture* depth = compositeDepth;
            const bool valid = target != nullptr && depth != nullptr && uintptr_t(target) != 1 && uintptr_t(depth) != 1 &&
                target->format == RenderFormat::R8G8B8A8_UNORM && RenderFormatIsDepth(depth->format) && target->scale == depth->scale;
            if (valid)
            {
                EdgeCodesArgs edgeArgs{ target, depth, s_flags };
                auto& edgeCmd = queue.enqueue();
                edgeCmd.type = RenderCommandType::XenosEdgeCodes;
                edgeCmd.xenos.args = g_intermediaryUploadAllocator.allocate(&edgeArgs, sizeof(edgeArgs));
                args.hostTexelOffsetSlots = 1u << composite.colorSlot;
            }
            else
            {
                static uint32_t s_logged = 0;
                if (s_logged++ < 5)
                    LOGF_IMPL(Utility, "Xenos", "edge AA: unexpected composite inputs (slot 0 fmt {} scale {}, depth fmt {} scale {})",
                        uintptr_t(target) > 1 ? int(target->format) : -1, uintptr_t(target) > 1 ? target->scale : 0.0f,
                        uintptr_t(depth) > 1 ? int(depth->format) : -1, uintptr_t(depth) > 1 ? depth->scale : 0.0f);
            }
        }
        // Foliage: depth first, then colour with early depth (g_foliagePrepass).
        {
            const bool foliage = ps != nullptr && ps->shaderCacheEntry != nullptr &&
                strncmp(ps->shaderCacheEntry->filename, "shaders/gta_trees/", 18) == 0;
            const auto stencilAlways = [&]()
            {
                return !args.stencilEnable || (args.stencilFunc == RenderComparisonFunction::ALWAYS &&
                    (!args.stencilTwoSided || args.stencilFuncCCW == RenderComparisonFunction::ALWAYS));
            };
            const bool depthOrdered = args.zFunc == RenderComparisonFunction::GREATER || args.zFunc == RenderComparisonFunction::GREATER_EQUAL ||
                args.zFunc == RenderComparisonFunction::LESS || args.zFunc == RenderComparisonFunction::LESS_EQUAL;
            args.foliagePrepass = g_foliagePrepass && foliage && !nullPixelShader && args.alphaTest && args.zEnable && args.zWriteEnable &&
                depthOrdered && !args.alphaBlendEnable && args.colorWriteEnable != 0 && stencilAlways() && args.depthBias == 0;
        }
        auto& cmd = queue.enqueue();
        cmd.type = RenderCommandType::XenosDraw;
        cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
        // Temporal AA (issue #47): accumulate the composite output, once per frame. The target is
        // the EDRAM surface the composite draws into (FB0; the resolve to the frontbuffer picks the
        // accumulated image up afterwards, and whatever the game draws after this - HUD - stays
        // crisp). The matrices come from the scene depth texture: the scene draws that filled
        // it recorded them with its depth surface.
        if (g_temporalAA && composite.valid && g_taaLastFrame != g_frameIndex)
        {
            GuestSurface* target = GetColorSurface(0);
            GuestTexture* depth = compositeDepth;
            if (target != nullptr && depth != nullptr && uintptr_t(depth) != 1 &&
                (target->format == RenderFormat::R16G16B16A16_FLOAT || target->format == RenderFormat::R8G8B8A8_UNORM) &&
                RenderFormatIsDepth(depth->format) && target->scale == depth->scale)
            {
                auto curIt = g_taaViewByTexture.find(depth);
                auto prevIt = g_taaPrevViewByTexture.find(depth);
                if (curIt != g_taaViewByTexture.end())
                {
                    // No previous view for this depth, or the last accumulated frame is not the one
                    // before this (a cut, the first frame after a load or the toggle): restart.
                    const bool reset = prevIt == g_taaPrevViewByTexture.end() || g_taaLastFrame + 1 != g_frameIndex;
                    if (prevIt == g_taaPrevViewByTexture.end())
                        g_taaStats.resetNoPrev++;
                    else if (reset)
                        g_taaStats.resetGap++;
                    else
                        g_taaStats.accumulated++;
                    g_taaLastView = curIt->second;
                    g_taaSceneDepth = curIt->second.surface;
                    g_taaLastPrevView = prevIt != g_taaPrevViewByTexture.end() ? prevIt->second : curIt->second;
                    const bool jittered = g_taaJitterFrame == g_frameIndex;
                    TaaArgs taaArgs{ target, depth, curIt->second,
                        prevIt != g_taaPrevViewByTexture.end() ? prevIt->second : curIt->second,
                        args.halfPixelX, args.halfPixelY, jittered ? g_taaFrameJitter[0] : 0.0f, jittered ? g_taaFrameJitter[1] : 0.0f,
                        TaaPhase(), reset };
                    const auto extent = [](float viewportEnd, int32_t scissorEnd, uint32_t size)
                    {
                        const uint32_t end = viewportEnd > 0.0f ? uint32_t(std::ceil(viewportEnd)) : size;
                        return std::clamp(std::min(end, scissorEnd > 0 ? uint32_t(scissorEnd) : size), 1u, size);
                    };
                    taaArgs.width = extent(args.viewport.x + args.viewport.width, args.scissor.right, target->width);
                    taaArgs.height = extent(args.viewport.y + args.viewport.height, args.scissor.bottom, target->height);
                    if (const uint32_t reg = GrainRegister(postFx); reg != 0 && g_taaGrainFrame == g_frameIndex && g_taaGrainStrength != 0.0f)
                    {
                        const auto constant = [&](uint32_t offset, uint32_t component) { return RegF(SHADER_CONSTANT_ALU + (256 + reg + offset) * 4 + component); };
                        GuestTexture* noise = g_boundTextures[3];
                        GuestTexture* luminance = g_boundTextures[5];
                        if (uintptr_t(noise) > 1 && uintptr_t(luminance) > 1)
                        {
                            TaaGrain& grain = taaArgs.grain;
                            grain.noise = noise;
                            grain.luminance = luminance;
                            grain.offsetX = constant(4, 0);
                            grain.offsetY = constant(4, 1);
                            grain.strength = g_taaGrainStrength * 1.1f * RegF(SHADER_CONSTANT_ALU + (256 + 208) * 4) * constant(0, 1); // Exposure, ToneMapParams.y
                            grain.desaturation = constant(1, 0);
                            grain.gamma = constant(1, 2);
                            for (uint32_t i = 0; i < 3; i++)
                                grain.colorCorrect[i] = constant(2, i);
                            for (uint32_t i = 0; i < 4; i++)
                                grain.colorShift[i] = constant(3, i);
                        }
                        static bool s_logged = false;
                        if (!std::exchange(s_logged, true))
                            LOGF_IMPL(Utility, "Xenos", "temporal AA: film grain {} (noise {}x{}, strength {}, gamma {}, desaturation {}, shift {})",
                                taaArgs.grain.noise != nullptr ? "on the shown image" : "left out, inputs missing",
                                uintptr_t(noise) > 1 ? noise->width : 0, uintptr_t(noise) > 1 ? noise->height : 0,
                                g_taaGrainStrength, constant(1, 2), constant(1, 0), constant(3, 3));
                    }
                    auto& taaCmd = queue.enqueue();
                    taaCmd.type = RenderCommandType::XenosTaa;
                    taaCmd.xenos.args = g_intermediaryUploadAllocator.allocate(&taaArgs, sizeof(taaArgs));
                    g_taaLastFrame = g_frameIndex;
                }
                else
                    g_taaStats.noView++;
            }
            else
            {
                g_taaStats.badInputs++;
                static uint32_t s_logged = 0;
                if (s_logged++ < 5)
                    LOGF_IMPL(Utility, "Xenos", "temporal AA: unexpected composite inputs (target fmt {}, depth fmt {} scale {})",
                        target != nullptr ? int(target->format) : -1,
                        uintptr_t(depth) > 1 ? int(depth->format) : -1, uintptr_t(depth) > 1 ? depth->scale : 0.0f);
            }
        }
        queue.submit();

        // EDRAM aliasing bookkeeping.
        if (TraceFrame())
            LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} target color 0x{:X} fmt {} write 0x{:X} depth 0x{:X} ztest {} zwrite {} pitch {} msaa {} scissor ({},{})-({},{}) viewport {}x{}+{}+{} winoff {:08X} vs 0x{:08X} ps 0x{:08X} verts {}",
                g_frameIndex, g_draws.load(), Reg(RB_COLOR_INFO) & 0xFFF, (Reg(RB_COLOR_INFO) >> 16) & 0xF, args.colorWriteEnable, Reg(RB_DEPTH_INFO) & 0xFFF,
                (Reg(RB_DEPTHCONTROL) >> 1) & 1, (Reg(RB_DEPTHCONTROL) >> 2) & 1, Reg(RB_SURFACE_INFO) & 0x3FFF, (Reg(RB_SURFACE_INFO) >> 16) & 3,
                args.scissor.left, args.scissor.top, args.scissor.right, args.scissor.bottom, args.viewport.width, args.viewport.height, args.viewport.x, args.viewport.y,
                Reg(PA_SC_WINDOW_OFFSET), info.vertexShaderAddress, info.pixelShaderAddress, args.vertexCount);
        if (TraceFrame() && args.extraTargets[0] != nullptr)
        {
            std::string mrt;
            for (uint32_t i = 0; i < 3 && args.extraTargets[i] != nullptr; i++)
                mrt += fmt::format(" rt{} {} write 0x{:X}", i + 1, static_cast<const void*>(args.extraTargets[i]), args.extraWriteMasks[i]);
            LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} mrt{}", g_frameIndex, g_draws.load(), mrt);
        }
        if (TraceFrame())
        {
            // Primitive type and, for small draws (fullscreen passes, marking rects), the first
            // three floats of the first vertices of stream 0 (big endian guest data).
            std::string verts;
            if (args.streamCount > 0 && args.streams[0].data != nullptr && args.streams[0].stride >= 12 && args.vertexCount <= 6)
            {
                const auto& stream = args.streams[0];
                const uint32_t count = std::min<uint32_t>(args.vertexCount, uint32_t(stream.size / stream.stride));
                for (uint32_t v = 0; v < count; v++)
                {
                    float xyz[3];
                    for (uint32_t c = 0; c < 3; c++)
                    {
                        uint32_t w;
                        memcpy(&w, reinterpret_cast<const uint8_t*>(stream.data) + size_t(v) * stream.stride + c * 4, 4);
                        xyz[c] = std::bit_cast<float>(ByteSwap(w));
                    }
                    verts += fmt::format(" ({:.4f} {:.4f} {:.4f})", xyz[0], xyz[1], xyz[2]);
                }
            }
            LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} prim {} index {} verts{}", g_frameIndex, g_draws.load(), info.primitiveType,
                info.indexAddress != 0 ? "yes" : "no", verts);

            // RELIBERTY_XENOS_TRACE_VERTICES=<shader name part>: all vertices of stream 0 (guest
            // big endian words) and the indices of matching traced draws, for offline geometry checks.
            static const char* s_traceVertices = Debug::Get("XENOS_TRACE_VERTICES");
            GuestShader* vertexTraceVs = s_traceVertices != nullptr ? GetShader(vsContainer, ResourceType::VertexShader) : nullptr;
            if (vertexTraceVs != nullptr && vertexTraceVs->shaderCacheEntry != nullptr && strstr(vertexTraceVs->shaderCacheEntry->filename, s_traceVertices) &&
                layout->streamCount > 0 && layout->streams[0].fetchConstant != kConstantFetch)
            {
                const uint32_t fetch0 = Reg(SHADER_CONSTANT_FETCH + layout->streams[0].fetchConstant * 2);
                const uint32_t fetch1 = Reg(SHADER_CONSTANT_FETCH + layout->streams[0].fetchConstant * 2 + 1);
                const uint32_t stride = layout->streams[0].stride, size = fetch1 & 0x03FFFFFC;
                const uint8_t* data = g_memory.base + GpuCP::GpuToGuest(fetch0 & 0x1FFFFFFC);
                for (uint32_t v = 0; stride != 0 && stride <= 256 && size_t(v + 1) * stride <= size && v < 65536; v++)
                {
                    std::string text;
                    for (uint32_t w = 0; w + 4 <= stride; w += 4)
                    {
                        uint32_t word;
                        memcpy(&word, data + size_t(v) * stride + w, 4);
                        text += fmt::format(" {:08X}", ByteSwap(word));
                    }
                    LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} vertex {}:{}", g_frameIndex, g_draws.load(), v, text);
                }
                if (info.indexAddress != 0 && info.count <= 0x40000)
                {
                    std::vector<uint32_t> indices(info.count);
                    if (info.index32)
                        CopyIndices(indices.data(), g_memory.base + GpuCP::GpuToGuest(info.indexAddress), info.count, info.indexEndian, true);
                    else
                    {
                        std::vector<uint16_t> shorts(info.count);
                        CopyIndices(shorts.data(), g_memory.base + GpuCP::GpuToGuest(info.indexAddress), info.count, info.indexEndian, false);
                        for (uint32_t i = 0; i < info.count; i++)
                            indices[i] = shorts[i];
                    }
                    for (uint32_t i = 0; i < info.count; i += 48)
                    {
                        std::string text;
                        for (uint32_t k = i; k < std::min(info.count, i + 48); k++)
                            text += fmt::format(" {}", indices[k]);
                        LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} indices {}:{}", g_frameIndex, g_draws.load(), i, text);
                    }
                }
            }
        }
        if (TraceFrame())
            LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} modecontrol 0x{:X} depthctl 0x{:08X} stencilrefmask 0x{:08X} back 0x{:08X} clip cntl 0x{:08X} vte 0x{:X} mode cntl 0x{:X} screen scissor {:08X} {:08X} vport {} {} {} {} ucp0 {} {} {} {}", g_frameIndex, g_draws.load(), Reg(0x2208), Reg(RB_DEPTHCONTROL), Reg(RB_STENCILREFMASK), Reg(RB_STENCILREFMASK_BF), Reg(PA_CL_CLIP_CNTL), Reg(PA_CL_VTE_CNTL), Reg(PA_SU_SC_MODE_CNTL),
                Reg(0x200E), Reg(0x200F), RegF(PA_CL_VPORT_XSCALE), RegF(PA_CL_VPORT_XOFFSET), RegF(PA_CL_VPORT_YSCALE), RegF(PA_CL_VPORT_YOFFSET),
                RegF(PA_CL_UCP_0_X), RegF(PA_CL_UCP_0_X + 1), RegF(PA_CL_UCP_0_X + 2), RegF(PA_CL_UCP_0_X + 3));
        if (TraceFrame())
            LOGF_IMPL(Utility, "Xenos", "trace f{} draw {} vtxcntl 0x{:X} colormask 0x{:08X} blend 0x{:08X} 0x{:08X} 0x{:08X} 0x{:08X} rt1 0x{:08X} rt2 0x{:08X} rt3 0x{:08X} colorcontrol 0x{:08X} alpharef {}", g_frameIndex, g_draws.load(), Reg(PA_SU_VTX_CNTL),
                Reg(RB_COLOR_MASK), Reg(RB_BLENDCONTROL0), Reg(0x2209), Reg(0x220A), Reg(0x220B), Reg(0x2003), Reg(0x2004), Reg(0x2005), Reg(RB_COLORCONTROL), RegF(RB_ALPHA_REF));
        if (TraceFrame() && args.colorWriteEnable != 0 && (Reg(RB_COLOR_INFO) & 0xFFF) == (Reg(RB_DEPTH_INFO) & 0xFFF))
            LOGF_IMPL(Utility, "Xenos", "trace f{} draw writes color at the depth base 0x{:X} format {} pitch {} vs 0x{:08X} ps 0x{:08X}", g_frameIndex,
                Reg(RB_COLOR_INFO) & 0xFFF, (Reg(RB_COLOR_INFO) >> 16) & 0xF, Reg(RB_SURFACE_INFO) & 0x3FFF, info.vertexShaderAddress, info.pixelShaderAddress);
        if (args.colorWriteEnable != 0)
        {
            // A sun shadow draw into stand-ins notes them, not the scene surfaces (which keep the
            // G-buffer's order of writes).
            NoteSurfaceWrite(shadowRasterScale != 0.0f ? g_boundColor : GetColorSurface(0));
            if (args.clipPlaneEnabled)
                g_clipPlaneSurfaces.insert(GetColorSurface(0));
            else
                g_clipPlaneSurfaces.erase(GetColorSurface(0));
            if (shadowRasterScale == 0.0f && IsReductionPass(psContainer, args.viewport))
                g_reductionSurfaces.insert(GetColorSurface(0));
            else
                g_reductionSurfaces.erase(GetColorSurface(0));
        }
        for (uint32_t i = 0; i < 3; i++)
        {
            if (args.extraTargets[i] != nullptr && args.extraWriteMasks[i] != 0)
                NoteSurfaceWrite(args.extraTargets[i]);
        }
        if (args.zWriteEnable || args.stencilEnable)
            NoteSurfaceWrite(shadowRasterScale != 0.0f ? g_boundDepth : GetDepthSurface());

        ++g_draws;
    }

    // ---------------------------------------------------------------------------------------
    // Live resolution scale change. Requested from the settings (any thread), applied by the
    // command processor at a frame boundary (after Present): every scale-dependent object (EDRAM
    // surfaces, resolve textures and everything derived from them) leaves the caches and is
    // recreated lazily at the new scale; the render thread waits for the GPU, drops its references
    // and framebuffer caches, and destroys the old objects through the deferred resource path.
    // Content that lives across frames (exposure adaptation, motion blur history) restarts once.
    // ---------------------------------------------------------------------------------------
    static std::atomic<float> g_requestedResolutionScale{ 0.0f };

    static void RequestResolutionScale(float scale)
    {
        scale = SnapResolutionScale(scale);
        Config::ResolutionScale = scale;
        g_requestedResolutionScale = scale;
        // Also from the live switch (<debug dir>/resolution_scale): the window follows (windowed
        // mode is the render resolution's size, issue #45).
        GameWindow::RequestRenderSize();
    }

    struct RescaleArgs
    {
        std::vector<GuestResource*>* resources;
        std::vector<uint32_t>* descriptors; // extra descriptors (depth-as-color stencil views)
        std::vector<std::unique_ptr<RenderTextureView>>* views; // those views, destroyed before the images
    };

    static void ApplyResolutionScaleChange()
    {
        if constexpr (Debug::kEnabled)
        {
            // <debug dir>/resolution_scale (number): request a scale (tests).
            std::error_code ec;
            if (Debug::LiveExists("resolution_scale"))
            {
                float value = 0.0f;
                if (FILE* f = Debug::OpenLive("resolution_scale"))
                {
                    if (fscanf(f, "%f", &value) != 1)
                        value = 0.0f;
                    fclose(f);
                }
                std::filesystem::remove(Debug::Live("resolution_scale"), ec);
                if (value > 0.0f)
                    RequestResolutionScale(value);
            }
            // <debug dir>/shadow_half_pixel (host | guest | mirror): half-pixel offset of the sun
            // shadow map geometry (issue #3; guest is the fix, host the old behaviour).
            if (Debug::LiveExists("shadow_half_pixel"))
            {
                char value[16] = {};
                if (FILE* f = Debug::OpenLive("shadow_half_pixel"))
                {
                    if (fscanf(f, "%15s", value) != 1)
                        value[0] = 0;
                    fclose(f);
                }
                std::filesystem::remove(Debug::Live("shadow_half_pixel"), ec);
                const int mode = strcmp(value, "host") == 0 ? 0 : strcmp(value, "guest") == 0 ? 1 : strcmp(value, "mirror") == 0 ? 2 : -1;
                if (mode >= 0)
                {
                    g_shadowHalfPixelMode = mode;
                    LOGF_IMPL(Utility, "Xenos", "shadow map half-pixel offset: {}", value);
                }
            }
            // <debug dir>/time_scale (number, 0.001-1): run the guest clock at that fraction of real
            // time (slow motion; 1 = normal), e.g. to hold the sun still for frame comparisons.
            if (Debug::LiveExists("time_scale"))
            {
                double value = 0.0;
                if (FILE* f = Debug::OpenLive("time_scale"))
                {
                    if (fscanf(f, "%lf", &value) != 1)
                        value = 0.0;
                    fclose(f);
                }
                std::filesystem::remove(Debug::Live("time_scale"), ec);
                if (value > 0.0)
                    SetGuestTimeScale(value);
            }
        }
        const float requested = g_requestedResolutionScale.exchange(0.0f);
        if (requested == 0.0f || requested == ResolutionScale())
            return;

        auto* resources = new std::vector<GuestResource*>();
        auto* descriptors = new std::vector<uint32_t>();
        auto* views = new std::vector<std::unique_ptr<RenderTextureView>>();
        for (auto& [key, surface] : g_surfaces)
            if (surface != nullptr)
                resources->push_back(surface);
        for (auto& [key, surface] : g_shadowTargets)
            if (surface != nullptr)
                resources->push_back(surface);
        // Colour resolves the game may keep sampling without resolving them again stay (see
        // g_carriedResolves); one fetched under several addresses (tiled resolves) is made again anyway.
        std::unordered_map<GuestTexture*, uint32_t> carry; // texture -> its address, ~0u for several
        for (auto& [address, texture] : g_resolveByAddress)
        {
            if (texture == nullptr || RenderFormatIsDepth(texture->format))
                continue;
            auto [it, inserted] = carry.emplace(texture, address);
            if (!inserted)
                it->second = ~0u;
        }
        for (auto& [key, texture] : g_resolveTextures)
            if (texture != nullptr)
            {
                auto it = carry.find(texture);
                if (it != carry.end() && it->second != ~0u)
                    g_carriedResolves[it->second] = texture;
                else
                    resources->push_back(texture);
            }
        for (auto& [key, cropped] : g_croppedResolves)
            if (cropped.texture != nullptr)
                resources->push_back(cropped.texture);
        for (auto& [key, atlas] : g_atlases)
            if (atlas.texture != nullptr)
                resources->push_back(atlas.texture);
        for (auto& [key, entry] : g_depthAsColor)
        {
            if (entry.texture != nullptr)
                resources->push_back(entry.texture);
            if (entry.stencilView != nullptr)
                views->push_back(std::move(entry.stencilView));
            if (entry.stencilDescriptorIndex != 0)
                descriptors->push_back(entry.stencilDescriptorIndex);
        }
        for (auto& [key, mipped] : g_mippedResolves)
            if (mipped.texture != nullptr)
                resources->push_back(mipped.texture);

        g_surfaces.clear();
        g_shadowTargets.clear();
        g_sunShadowPass = SunShadowPass::None;
        g_sunShadowDepth = nullptr;
        g_surfaceDrawMsaa.clear();
        g_surfaceWrites.clear();
        g_pendingDepthRestores.clear();
        g_clipPlaneSurfaces.clear();
        g_reductionSurfaces.clear();
        g_reductionTextures.clear();
        g_resolveTextures.clear();
        g_resolveSources.clear();
        g_resolveByAddress.clear();
        ++g_resolveEpoch;
        g_resolveGenerations.clear();
        g_resolveRegions.clear();
        g_croppedResolves.clear();
        g_atlases.clear();
        g_depthAsColor.clear();
        g_mippedResolves.clear();
        g_pendingTwinClears.clear();
        // Temporal AA: the history is sized with the scale and its matrices with the depth
        // resolves, which are all recreated below. ProcTaa drops its textures on the size change;
        // this forgets the views so the next composite resets.
        g_taaViews.clear();
        g_taaViewByTexture.clear();
        g_taaPrevViewByTexture.clear();
        g_taaMaterials.clear();
        g_taaLastFrame = ~0u;
        g_taaSceneDepth = nullptr;
        {
            std::lock_guard lock(g_debugSurfacesMutex);
            g_debugSurfaces.clear();
            g_debugTextures.clear();
            g_depthAsColorDebug.clear();
        }
        {
            std::lock_guard lock(g_debugMippedMutex);
            g_debugMipped.clear();
        }
        g_boundColor = reinterpret_cast<GuestSurface*>(uintptr_t(1));
        g_boundDepth = reinterpret_cast<GuestSurface*>(uintptr_t(1));
        std::fill(std::begin(g_boundTextures), std::end(g_boundTextures), reinterpret_cast<GuestTexture*>(uintptr_t(1)));

        LOGF_IMPL(Utility, "Xenos", "resolution scale {} -> {}: {} render targets and resolve textures recreated", ResolutionScale(), requested, resources->size());
        g_resolutionScale = requested;

        RescaleArgs args{ resources, descriptors, views };
        RenderCommand cmd;
        cmd.type = RenderCommandType::XenosRescale;
        cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&args, sizeof(args));
        g_renderQueue.enqueue(cmd);
    }

    // Render thread: see ApplyResolutionScaleChange.
    static void ProcRescale(const RenderCommand& cmd)
    {
        // No GPU wait here (Video::WaitForGPU would restart command list 0, possibly the one being
        // recorded): everything the frames in flight may still use is released with this frame's
        // temporary resources, after its fence.
        const auto& args = *reinterpret_cast<const RescaleArgs*>(cmd.xenos.args);
        FlushBarriers();
        for (auto& [key, framebuffer] : g_mrtFramebuffers)
            g_tempFramebuffers[g_frame].push_back(std::move(framebuffer));
        for (auto& [key, framebuffer] : g_depthToColorFramebuffers)
            g_tempFramebuffers[g_frame].push_back(std::move(framebuffer));
        g_mrtFramebuffers.clear();
        g_depthToColorFramebuffers.clear();
        g_renderTarget = nullptr;
        g_depthStencil = nullptr;
        std::fill(std::begin(g_extraRenderTargets), std::end(g_extraRenderTargets), nullptr);
        std::fill(std::begin(g_textures), std::end(g_textures), nullptr);
        g_framebuffer = nullptr;
        g_pendingResolves.clear();
        g_pendingSurfaceCopies.clear();
        g_presentSurface = nullptr;
        g_dirtyStates.renderTargetAndDepthStencil = true;
        for (uint32_t descriptor : *args.descriptors)
            g_tempDescriptors[g_frame].push_back(descriptor);
        for (auto& view : *args.views)
            if (view != nullptr)
                g_tempTextureViews[g_frame].push_back(std::move(view));
        for (GuestResource* resource : *args.resources)
            g_tempResources[g_frame].push_back(resource);
        // Same batch as the depth resolves above. ProcTaa may not run this frame (pause menu).
        RetireTaaTargets();
        delete args.resources;
        delete args.descriptors;
        delete args.views;
    }

}

void Video::RequestResolutionScale(float scale)
{
    XenosBridge::RequestResolutionScale(scale);
}

void Video::XenosDraw(const GpuCP::DrawInfo& info)
{
    static const bool s_disabled = Debug::Get("XENOS_DISABLE") != nullptr;
    if (s_disabled)
        return;
    XenosBridge::EnsureDevice();
    const uint32_t modeControl = XenosBridge::Reg(XenosBridge::RB_MODECONTROL) & 7;
    if (!XenosBridge::TileDedupBegin(info))
    {
        if (XenosBridge::g_drawWatchActive && modeControl != 6)
            XenosBridge::DrawWatchDedup(info);
        return;
    }
    if (modeControl == 6) // EDRAM copy (resolve)
        XenosBridge::Resolve();
    else if (static const bool s_skipDepthOnly = Debug::Get("XENOS_SKIP_DEPTH_ONLY") != nullptr;
        modeControl == 4 || (modeControl == 5 && !s_skipDepthOnly)) // color + depth, depth only
        XenosBridge::Draw(info, modeControl == 5);
}

void Video::XenosSwap()
{
    XenosBridge::FlushTwinClears(-1);
    XenosBridge::EnsureDevice();
    XenosBridge::TrimVertexBufferCache();

    // The frontbuffer is the destination of the last resolve before the swap.
    GuestSurface* surface = nullptr;
    if (auto it = XenosBridge::g_resolveSources.find(GpuCP::GetLastResolveAddress()); it != XenosBridge::g_resolveSources.end())
        surface = it->second;

    XenosBridge::g_presenting = surface != nullptr;
    // The renderer resets its bound targets at the start of every frame.
    XenosBridge::g_boundColor = reinterpret_cast<GuestSurface*>(uintptr_t(1));
    XenosBridge::g_boundDepth = reinterpret_cast<GuestSurface*>(uintptr_t(1));
    // ...and every texture slot (BeginCommandList): bind them again in the next frame.
    static const bool s_keepBoundTextures = Debug::Get("XENOS_KEEP_BOUND_TEXTURES") != nullptr; // old behaviour (A/B)
    if (!s_keepBoundTextures)
        std::fill(std::begin(XenosBridge::g_boundTextures), std::end(XenosBridge::g_boundTextures), reinterpret_cast<GuestTexture*>(uintptr_t(1)));
    if (XenosBridge::g_frameSummaryEnabled)
    {
        auto& summary = XenosBridge::g_frameSummary;
        LOGF_IMPL(Utility, "Xenos", "frame {} summary: sun draws {} slot6 0x{:08X} fmt {} reflparams {:.3f} {:.3f} {:.3f} {:.3f} reflection resolves {} adapt elapsed {:.4f} time {:.3f} min {:.3f} max {:.3f} exposure {:.4f} globalScalars {:.3f} {:.3f} {:.3f} {:.3f}",
            XenosBridge::g_frameIndex, summary.sunDraws, summary.slot6, summary.slot6Format, summary.reflectionParams[0], summary.reflectionParams[1],
            summary.reflectionParams[2], summary.reflectionParams[3], summary.reflectionResolves,
            summary.adapt[0], summary.adapt[1], summary.adapt[2], summary.adapt[3], summary.exposure,
            summary.globalScalars[0], summary.globalScalars[1], summary.globalScalars[2], summary.globalScalars[3]);
        summary = {};
    }
    XenosBridge::DrawWatchEndFrame();
    ++XenosBridge::g_frameIndex;
    XenosBridge::EvictUnusedTextures();
    BoundsStore::Poll();
    TestSwitches::PerFrame();
    XenosBridge::EndTilePass();

    XenosBridge::g_casterState = {};
    XenosBridge::g_sunShadowPass = XenosBridge::SunShadowPass::None;
    XenosBridge::g_sunShadowDepth = nullptr;
    // Temporal AA (issue #47): this frame's recorded views become the previous frame's, and the
    // jitter pattern moves on with every frame.
    XenosBridge::g_taaPrevViewByTexture = std::move(XenosBridge::g_taaViewByTexture);
    XenosBridge::g_taaViewByTexture.clear();
    XenosBridge::g_taaViews.clear();
    XenosBridge::g_taaMaterials.clear();
    XenosBridge::g_taaSpreadSurface = nullptr;
    ++XenosBridge::g_taaJitterIndex;
    // Temporal AA health, every 120 frames: logged when composites were not accumulated (or with
    // a debug view on, the matrices of the last composite too). A silent log means every frame
    // accumulated.
    if (XenosBridge::g_temporalAA && (XenosBridge::g_taaJitterIndex % 120) == 0)
    {
        const auto& st = XenosBridge::g_taaStats;
        if (st.resetNoPrev + st.resetGap + st.noView + st.badInputs != 0 || XenosBridge::g_taaDebugView != 0)
            LOGF_IMPL(Utility, "Xenos", "temporal AA: last 120 frames: {} accumulated, {} reset (no previous view), {} reset (frame gap), {} no view, {} bad inputs",
                st.accumulated, st.resetNoPrev, st.resetGap, st.noView, st.badInputs);
        XenosBridge::g_taaStats = {};
        if (XenosBridge::g_taaDebugView != 0)
        {
            std::vector<std::pair<uint32_t, std::string>> top;
            for (const auto& [name, count] : XenosBridge::g_taaUnjittered)
                top.emplace_back(count, name);
            std::sort(top.rbegin(), top.rend());
            for (size_t i = 0; i < top.size() && i < 25; i++)
                LOGF_IMPL(Utility, "Xenos", "temporal AA: not jittered: {} draws {}", top[i].first, top[i].second);
            XenosBridge::g_taaUnjittered.clear();
            LOGF_IMPL(Utility, "Xenos", "temporal AA: view-projection spread within a frame (max over 120 frames): {}", XenosBridge::g_taaViewSpread);
            XenosBridge::g_taaViewSpread = 0.0f;
        }
        if (XenosBridge::g_taaDebugView != 0)
            for (const auto* v : { &XenosBridge::g_taaLastView, &XenosBridge::g_taaLastPrevView })
                LOGF_IMPL(Utility, "Xenos", "temporal AA: {} view from {}: [{} {} {} {}] [{} {} {} {}] [{} {} {} {}] [{} {} {} {}] vp {} {} {} {} {} {}",
                    v == &XenosBridge::g_taaLastView ? "current" : "previous", v->shader != nullptr ? v->shader : "-",
                    v->rows[0][0], v->rows[0][1], v->rows[0][2], v->rows[0][3], v->rows[1][0], v->rows[1][1], v->rows[1][2], v->rows[1][3],
                    v->rows[2][0], v->rows[2][1], v->rows[2][2], v->rows[2][3], v->rows[3][0], v->rows[3][1], v->rows[3][2], v->rows[3][3],
                    v->xScale, v->xOffset, v->yScale, v->yOffset, v->zScale, v->zOffset);
    }
    {
        static uint32_t s_check = 0;
        if ((++s_check % 30) == 1)
        {
            float scale = Config::ExposureScale > 0.0f ? float(Config::ExposureScale) : 1.0f;
            if (const char* v = Debug::Get("XENOS_EXPOSURE_SCALE"); v != nullptr && atof(v) > 0.0)
                scale = float(atof(v));
            if (FILE* f = Debug::OpenLive("exposure_scale"))
            {
                float v = 0.0f;
                if (fscanf(f, "%f", &v) == 1 && v > 0.0f)
                    scale = v;
                fclose(f);
            }
            if (scale != XenosBridge::g_exposureScale)
                LOGF_IMPL(Utility, "Xenos", "exposure scale {:.2f}", scale);
            XenosBridge::g_exposureScale = scale;
        }
    }
    {
        static uint32_t s_check = 0;
        if ((++s_check % 30) == 1)
        {
            bool enabled = Config::EdgeAntiAliasing;
            if (FILE* f = Debug::OpenLive("edge_aa"))
            {
                int v = 0;
                if (fscanf(f, "%d", &v) == 1)
                    enabled = v != 0;
                fclose(f);
            }
            if (enabled != XenosBridge::g_edgeAntiAliasing)
                LOGF_IMPL(Utility, "Xenos", "edge anti-aliasing {}", enabled ? "on" : "off");
            XenosBridge::g_edgeAntiAliasing = enabled;

            std::error_code ec;
            if (Debug::LiveExists("gpu_profile"))
            {
                std::ifstream in(Debug::Live("gpu_profile"));
                std::string text;
                in >> text;
                in.close();
                std::filesystem::remove(Debug::Live("gpu_profile").c_str(), ec);
                g_profileRequest = text == "draws" ? 2 : 1;
            }

            DisplaySync::SetTimeline(Debug::LiveExists("frame_timeline"));

            int presentMode = -1;
            if (Debug::LiveExists("present_mode"))
            {
                std::ifstream in(Debug::Live("present_mode"));
                std::string text;
                in >> text;
                presentMode = text == "fifo" ? VK_PRESENT_MODE_FIFO_KHR : text == "mailbox" ? VK_PRESENT_MODE_MAILBOX_KHR :
                    text == "immediate" ? VK_PRESENT_MODE_IMMEDIATE_KHR : -1;
            }
            g_presentModeRequest = presentMode;

            uint32_t splitDraws = 200;
            if (FILE* f = Debug::OpenLive("submit_split"))
            {
                if (fscanf(f, "%u", &splitDraws) != 1)
                    splitDraws = 200;
                fclose(f);
            }
            if (g_submitSplitDraws.exchange(splitDraws) != splitDraws)
                LOGF_IMPL(Utility, "Xenos", "frame submitted in parts of {} draws{}", splitDraws, splitDraws == 0 ? " (off: one job)" : "");

            bool foliagePrepass = true;
            if (FILE* f = Debug::OpenLive("foliage_prepass"))
            {
                int v = 0;
                if (fscanf(f, "%d", &v) == 1)
                    foliagePrepass = v != 0;
                fclose(f);
            }
            if (foliagePrepass != XenosBridge::g_foliagePrepass)
                LOGF_IMPL(Utility, "Xenos", "foliage depth prepass {}", foliagePrepass ? "on" : "off");
            XenosBridge::g_foliagePrepass = foliagePrepass;

            bool temporal = Config::TemporalAA;
            if (FILE* f = Debug::OpenLive("taa"))
            {
                int v = 0;
                if (fscanf(f, "%d", &v) == 1)
                {
                    temporal = v != 0;
                    XenosBridge::g_taaDebugView = v == 2 || v == 3 ? uint32_t(v) : 0;
                }
                fclose(f);
            }
            if (FILE* f = Debug::OpenLive("taa_record"))
            {
                uint32_t frames = 0;
                if (fscanf(f, "%u", &frames) == 1)
                    XenosBridge::g_taaRecordRequest = std::min(frames, 128u);
                fclose(f);
                std::error_code ec;
                std::filesystem::remove(Debug::Live("taa_record"), ec);
            }
            int32_t phase = -1;
            if (FILE* f = Debug::OpenLive("taa_phase"))
            {
                if (fscanf(f, "%d", &phase) != 1 || phase < 0 || phase > 7)
                    phase = -1;
                fclose(f);
            }
            XenosBridge::g_taaFixedPhase = phase;
            XenosBridge::g_taaClipGamma = 1.25f;
            XenosBridge::g_taaHistoryBlend = 0.97f;
            if (FILE* f = Debug::OpenLive("taa_tune"))
            {
                float gamma = 0.0f, blend = 0.0f;
                if (fscanf(f, "%f %f", &gamma, &blend) == 2 && gamma > 0.0f && blend >= 0.0f && blend < 1.0f)
                {
                    XenosBridge::g_taaClipGamma = gamma;
                    XenosBridge::g_taaHistoryBlend = blend;
                }
                fclose(f);
            }
            XenosBridge::g_taaUnionFrames = 3;
            XenosBridge::g_taaUnionFramesMoving = 3;
            XenosBridge::g_taaDynamicBlend = 0.5f;
            if (FILE* f = Debug::OpenLive("taa_dynamic"))
            {
                float blend = 0.5f;
                if (fscanf(f, "%f", &blend) == 1)
                    XenosBridge::g_taaDynamicBlend = std::min(blend, 0.97f);
                fclose(f);
            }
            XenosBridge::g_taaSharpen = 0.6f;
            if (FILE* f = Debug::OpenLive("taa_sharpen"))
            {
                float amount = 0.0f;
                if (fscanf(f, "%f", &amount) == 1)
                    XenosBridge::g_taaSharpen = std::clamp(amount, 0.0f, 2.0f);
                fclose(f);
            }
            XenosBridge::g_taaRange = true;
            if (FILE* f = Debug::OpenLive("taa_range"))
            {
                int on = 1;
                if (fscanf(f, "%d", &on) == 1)
                    XenosBridge::g_taaRange = on != 0;
                fclose(f);
            }
            if (FILE* f = Debug::OpenLive("taa_union"))
            {
                uint32_t frames = 3, moving = 3;
                if (fscanf(f, "%u %u", &frames, &moving) >= 1)
                {
                    XenosBridge::g_taaUnionFrames = std::min(frames, 3u);
                    XenosBridge::g_taaUnionFramesMoving = std::min(moving, 3u);
                }
                fclose(f);
            }
            XenosBridge::g_overlayBiasOverride = -1;
            XenosBridge::g_taaDitherOpaqueA2M = Debug::LiveExists("taa_a2m_dither");
            XenosBridge::g_taaJitterScale = 1.0f;
            if (FILE* f = Debug::OpenLive("taa_jitter_scale"))
            {
                float scale = 1.0f;
                if (fscanf(f, "%f", &scale) == 1)
                    XenosBridge::g_taaJitterScale = scale;
                fclose(f);
            }
            XenosBridge::g_taaNoJitter.clear();
            if (FILE* f = Debug::OpenLive("taa_nojitter"))
            {
                char line[512] = {};
                if (fgets(line, sizeof(line), f) != nullptr)
                    for (char* token = strtok(line, ", \n"); token != nullptr; token = strtok(nullptr, ", \n"))
                        XenosBridge::g_taaNoJitter.emplace_back(token);
                fclose(f);
            }
            if (FILE* f = Debug::OpenLive("overlay_bias"))
            {
                int constant = 0;
                float slope = 0.0f;
                if (fscanf(f, "%d %f", &constant, &slope) == 2 && constant >= 0)
                {
                    XenosBridge::g_overlayBiasOverride = constant;
                    XenosBridge::g_overlaySlopeOverride = slope;
                }
                fclose(f);
            }
            if (temporal != XenosBridge::g_temporalAA)
                LOGF_IMPL(Utility, "Xenos", "temporal anti-aliasing {}", temporal ? "on" : "off");
            XenosBridge::g_temporalAA = temporal;

            bool filtering = Config::ShadowFiltering;
            if (FILE* f = Debug::OpenLive("shadow_filter"))
            {
                int v = 0;
                if (fscanf(f, "%d", &v) == 1)
                    filtering = v != 0;
                fclose(f);
            }
            XenosBridge::g_shadowRotate = true;
            if (FILE* f = Debug::OpenLive("shadow_rotate"))
            {
                int v = 1;
                if (fscanf(f, "%d", &v) == 1)
                    XenosBridge::g_shadowRotate = v != 0;
                fclose(f);
            }
            static float s_loggedMapScale = 0.0f;
            if (XenosBridge::ShadowMapScale() != s_loggedMapScale)
                LOGF_IMPL(Utility, "Xenos", "sun shadow map at scale {} (scene scale {})", XenosBridge::ShadowMapScale(), XenosBridge::ResolutionScale());
            s_loggedMapScale = XenosBridge::ShadowMapScale();

            float bias = 0.0f;
            bool biasFromFile = false;
            if (FILE* f = Debug::OpenLive("shadow_bias"))
            {
                if (fscanf(f, "%f", &bias) == 1)
                    biasFromFile = true;
                fclose(f);
            }
            // A map finer than the guest loses the texel-size margin the sun compare relies on
            // (issue #3: about 2e-4 of the stored value at 1x). shadow_bias replaces this, including 0.
            if (!biasFromFile && XenosBridge::ShadowMapScale() > 1.01f)
                bias = 0.0002f;
            if (filtering != XenosBridge::g_shadowFiltering || bias != XenosBridge::g_shadowBias)
                LOGF_IMPL(Utility, "Xenos", "shadow filtering {}, bias {}", filtering ? "on" : "off", bias);
            XenosBridge::g_shadowFiltering = filtering;
            XenosBridge::g_shadowBias = bias;
        }
    }
    {
        static uint32_t s_check = 0;
        static const bool s_env = XenosBridge::g_noConstantFetches;
        std::error_code ec;
        if ((++s_check % 15) == 0)
        {
            const bool off = s_env || Debug::LiveExists("no_constant_fetches");
            if (off != XenosBridge::g_noConstantFetches)
                LOGF_IMPL(Utility, "Xenos", "constant vertex fetches {}", off ? "off (vertex data read)" : "on");
            XenosBridge::g_noConstantFetches = off;
        }
    }
    // <debug dir>/dump_mem: lines of "<gpu address hex> <size hex>"; each range is written to
    // <debug dir>/mem_<address>.bin and the request file removed (debug: textures, buffers).
    {
        static uint32_t s_check = 0;
        if ((++s_check % 15) == 0)
        {
            if (FILE* f = Debug::OpenLive("dump_mem"))
            {
                unsigned address = 0, size = 0;
                while (fscanf(f, " %x %x", &address, &size) == 2)
                {
                    if (size == 0 || size > 0x1000000)
                        continue;
                    const std::string name = (Debug::LiveDirectory() / fmt::format("mem_{:08X}.bin", address)).string();
                    if (FILE* out = OpenHostFile(name, "wb"))
                    {
                        fwrite(g_memory.base + GpuCP::GpuToGuest(address), 1, size, out);
                        fclose(out);
                    }
                    LOGF_IMPL(Utility, "Xenos", "dumped {:08X} size {:X} to {}", address, size, name);
                }
                fclose(f);
                std::error_code removeEc;
                std::filesystem::remove(Debug::Live("dump_mem"), removeEc);
            }
        }
    }
    // <debug dir>/skip_shader: skip draws by shader name (see g_skipShaders).
    {
        static uint32_t s_check = 0;
        if ((++s_check % 15) == 0)
        {
            std::vector<std::string> patterns;
            if (FILE* f = Debug::OpenLive("skip_shader"))
            {
                char line[512] = {};
                if (fgets(line, sizeof(line), f))
                {
                    std::string text(line), item;
                    for (char c : text)
                    {
                        if (c == ',' || c == '\n' || c == '\r' || c == ' ')
                        {
                            if (!item.empty()) patterns.push_back(item);
                            item.clear();
                        }
                        else
                            item += c;
                    }
                    if (!item.empty()) patterns.push_back(item);
                }
                fclose(f);
            }
            if (patterns != XenosBridge::g_skipShaders)
            {
                std::string list;
                for (const auto& p : patterns) list += (list.empty() ? "" : ",") + p;
                LOGF_IMPL(Utility, "Xenos", "shader skip: {}", list.empty() ? std::string("off") : list);
            }
            XenosBridge::g_skipShaders = std::move(patterns);
        }
    }
    {
        static uint32_t s_check = 0;
        if ((++s_check % 15) == 0)
        {
            std::error_code ec;
            const bool on = Debug::LiveExists("upload_barrier");
            if (on != XenosBridge::g_uploadBarrier)
                LOGF_IMPL(Utility, "Xenos", "upload barrier {}", on ? "on" : "off");
            XenosBridge::g_uploadBarrier = on;
        }
    }
    {
        static uint32_t s_check = 0;
        if ((++s_check % 15) == 0)
        {
            uint32_t mask = 0;
            if (FILE* f = Debug::OpenLive("pass_barrier"))
            {
                if (fscanf(f, "%u", &mask) != 1)
                    mask = 0;
                fclose(f);
            }
            // RELIBERTY_XENOS_PASS_BARRIER=<mask>: the same bits from the start (the headless runner
            // recreates the live directory, so a prepared file would be gone).
            if (const char* env = Debug::Get("XENOS_PASS_BARRIER"))
                mask |= uint32_t(strtoul(env, nullptr, 0));
            std::error_code ec;
            XenosBridge::g_barrierSplitOnly = Debug::LiveExists("barrier_split");
            XenosBridge::g_barrierRebind = Debug::LiveExists("barrier_rebind");
            if (mask != XenosBridge::g_passBarrierMask.load())
                LOGF_IMPL(Utility, "Xenos", "pass barrier mask {}", mask);
            XenosBridge::g_passBarrierMask = mask;
        }
    }
    // <debug dir>/barrier_shader: barrier before draws by shader name (see g_barrierShaders).
    {
        static uint32_t s_check = 0;
        if ((++s_check % 15) == 0)
        {
            std::vector<std::string> patterns;
            if (FILE* f = Debug::OpenLive("barrier_shader"))
            {
                char line[512] = {};
                if (fgets(line, sizeof(line), f))
                {
                    std::string text(line), item;
                    for (char c : text)
                    {
                        if (c == ',' || c == '\n' || c == '\r' || c == ' ')
                        {
                            if (!item.empty()) patterns.push_back(item);
                            item.clear();
                        }
                        else
                            item += c;
                    }
                    if (!item.empty()) patterns.push_back(item);
                }
                fclose(f);
            }
            if (patterns != XenosBridge::g_barrierShaders)
            {
                std::string list;
                for (const auto& p : patterns) list += (list.empty() ? "" : ",") + p;
                LOGF_IMPL(Utility, "Xenos", "shader barrier: {}", list.empty() ? std::string("off") : list);
            }
            XenosBridge::g_barrierShaders = std::move(patterns);
        }
    }
    // <debug dir>/skip_casters: skip sun shadow casters (see CasterSkip), re-read every 15 frames.
    {
        static uint32_t s_check = 0;
        if ((++s_check % 15) == 0)
        {
            XenosBridge::CasterSkip skip;
            if (FILE* f = Debug::OpenLive("skip_casters"))
            {
                char kind = 0;
                unsigned first = 0, last = 0;
                const int n = fscanf(f, " %c%u-%u", &kind, &first, &last);
                fclose(f);
                if (n >= 1 && kind == 's')
                {
                    skip.active = true;
                    skip.skinnedOnly = true;
                }
                else if (n >= 2 && (kind == 'b' || kind == 'c'))
                {
                    skip.active = true;
                    skip.byBatch = kind == 'b';
                    skip.first = first;
                    skip.last = n == 3 ? last : first;
                }
            }
            auto& current = XenosBridge::g_casterSkip;
            if (skip.active != current.active || skip.byBatch != current.byBatch || skip.skinnedOnly != current.skinnedOnly || skip.first != current.first || skip.last != current.last)
                LOGF_IMPL(Utility, "Xenos", "shadow caster skip: {}", !skip.active ? std::string("off") : skip.skinnedOnly ? std::string("skinned") :
                    fmt::format("{} {}-{}", skip.byBatch ? "batches" : "casters", skip.first, skip.last));
            current = skip;
        }
    }
    // `touch <debug dir>/clamp_blend`: old 7e3 blend clamping while the file exists (A/B tests).
    {
        static uint32_t s_check = 0;
        static const bool s_env = XenosBridge::g_clampBlendSource;
        std::error_code ec;
        if ((++s_check % 15) == 0)
        {
            const bool clamp = s_env || Debug::LiveExists("clamp_blend");
            if (clamp != XenosBridge::g_clampBlendSource)
                LOGF_IMPL(Utility, "Xenos", "7e3 blend source clamp {}", clamp ? "on" : "off");
            XenosBridge::g_clampBlendSource = clamp;
        }
    }
    // `touch <debug dir>/trace`: trace the next frame (draw details and the packet stream).
    {
        XenosBridge::g_traceThisFrame = false;
        std::error_code ec;
        if (Debug::kEnabled && Debug::LiveExists("trace"))
        {
            std::filesystem::remove(Debug::Live("trace").c_str(), ec);
            XenosBridge::g_traceThisFrame = true;
            LOGF_IMPL(Utility, "Xenos", "tracing frame {}", XenosBridge::g_frameIndex);
        }
        GpuCP::SetPacketTrace(XenosBridge::TraceFrame());
    }
    if constexpr (Debug::kEnabled)
        CrashReport::PollTest();

    // Gameplay start (for input recording/replay): the first run of 10 frames with a 3D scene after
    // a save was opened for loading (XamContentCreateEx arms it); loading screens draw far less.
    {
        extern std::atomic<int64_t> g_gameplayStartNs;
        extern std::atomic<bool> g_gameplayStartArmed;
        extern std::atomic<bool> g_gameplayShown;
        static uint64_t s_lastDraws = 0;
        static uint32_t s_busyFrames = 0;
        const uint64_t draws = XenosBridge::g_draws.load();
        s_busyFrames = draws - s_lastDraws >= 300 ? s_busyFrames + 1 : 0;
        s_lastDraws = draws;
        // GTA IV's first ~11 frames draw as much as the world does, hence the longer run.
        if (s_busyFrames >= 60)
            g_gameplayShown = true;
        if (s_busyFrames >= 10 && g_gameplayStartArmed.exchange(false))
        {
            g_gameplayStartNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            LOGF_IMPL(Utility, "Xenos", "gameplay started at swap #{}", XenosBridge::g_frameIndex);
        }
    }

    // The frontbuffer's real size comes from its resolve (host surfaces are square).
    XenosBridge::PresentArgs presentArgs{ surface, 0, 0, XenosBridge::g_frameIndex };
    if (surface != nullptr)
    {
        presentArgs.width = surface->width;
        presentArgs.height = surface->height;
        if (auto it = XenosBridge::g_resolveByAddress.find(GpuCP::GetLastResolveAddress()); it != XenosBridge::g_resolveByAddress.end() && it->second != nullptr)
        {
            presentArgs.width = std::min(presentArgs.width, it->second->width);
            presentArgs.height = std::min(presentArgs.height, it->second->height);
        }
    }

    RenderCommand cmd;
    cmd.type = RenderCommandType::XenosPresentSurface;
    cmd.xenos.args = g_intermediaryUploadAllocator.allocate(&presentArgs, sizeof(presentArgs));
    g_renderQueue.enqueue(cmd);

    static uint32_t s_swaps = 0;
    if ((++s_swaps % 600) == 1)
    {
        LOGF_IMPL(Utility, "Xenos", "swap #{}: {} draws translated, {} skipped, {} surfaces, {} resolve textures, {} vertex layouts, {} textures ({} evicted, {} uploads, {} unsupported), frontbuffer={}",
            s_swaps, XenosBridge::g_draws.load(), XenosBridge::g_skippedDraws.load(), XenosBridge::g_surfaces.size(),
            XenosBridge::g_resolveTextures.size(), XenosBridge::g_vertexLayouts.size(), XenosBridge::g_textureCache.size(),
            XenosBridge::g_texturesEvicted, XenosBridge::g_textureUploads.load(), XenosBridge::g_unsupportedTextures.load(), surface != nullptr ? "yes" : "no");
        LOGF_IMPL(Utility, "Xenos", "draws without pixel shader (no color output): {}, tile replays skipped {}, tile dedup fallbacks {}",
            XenosBridge::g_depthOnlyNoPs.load(), XenosBridge::g_tileSkipped.load(), XenosBridge::g_tileFallbacks.load());
        LOGF_IMPL(Utility, "Xenos", "depth-only draws {}, indices {}, under 300 indices {}, depth-as-color updates {}",
            XenosBridge::g_depthOnlyDraws.load(), XenosBridge::g_depthOnlyIndices.load(), XenosBridge::g_depthOnlySmall.load(), XenosBridge::g_depthAsColorUpdates.load());
        LOGF_IMPL(Utility, "Xenos", "vertex buffer cache: {} entries, {} checks ({} MB hashed), {} uploads ({} MB), {} index uploads",
            XenosBridge::g_vertexBufferCache.size(), XenosBridge::g_vertexBufferChecks.load(), XenosBridge::g_vertexBufferCheckBytes.load() >> 20,
            XenosBridge::g_vertexBufferUploads.load(), XenosBridge::g_vertexBufferUploadBytes.load() >> 20,
            XenosBridge::g_indexBufferUploads.load());
        LOGF_IMPL(Utility, "Xenos", "clears {}, EDRAM color->depth {}, depth restores {}, downsample resolves {}, atlas copies {}, depth-only with stand-in PS {}, skipped: internal shaders {} (only VS internal {}, only PS internal {}), unknown shaders {}, vertex layout {}, streams {}, rect lists {}",
            XenosBridge::g_emulatedClears.load(), XenosBridge::g_colorToDepthConversions.load(), XenosBridge::g_depthRestores.load(), XenosBridge::g_downsampleResolves.load(), XenosBridge::g_atlasCopies.load(), XenosBridge::g_nullPixelShaderDraws.load(), XenosBridge::g_skipInternal.load(), XenosBridge::g_skipInternalVsOnly.load(), XenosBridge::g_skipInternalPsOnly.load(),
            XenosBridge::g_skipNoShader.load(), XenosBridge::g_skipLayout.load(),
            XenosBridge::g_skipStream.load(), XenosBridge::g_skipRect.load());
    }

    Video::Present();
    XenosBridge::ApplyResolutionScaleChange();
}
