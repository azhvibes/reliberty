// Temporal anti-aliasing for GTA IV (LibertyRecomp's Xenos bridge, issue #47).
//
// The console rendered the G-buffer with 2x MSAA; the host renders one sample, so sub-pixel
// geometry, specular sparkle and alpha-tested edges shimmer while the camera moves. This pass
// accumulates the final composite (rage_postfx/12-19, tonemapped LDR) over frames:
//
// - The bridge jitters gWorldViewProj (vertex shader registers c8-c11, tagged by XenosRecomp) by
//   a sub-pixel Halton offset each frame, and records the unjittered matrix, the viewport
//   registers it drew with and the depth surface for every scene draw (reprojecting with the
//   unjittered matrices keeps the history on the centred grid). The composite's slot 1 is that depth
//   surface's resolve, so at the composite the current and previous frame's matrices are known.
// - This pass reconstructs each pixel's clip position from its depth and the current frame's
//   inverse matrix, reprojects it with the previous frame's matrix, and samples the accumulated
//   history at that position (manual Catmull-Rom, no sampler state needed). The motion of the
//   nearest depth in the 3x3 neighbourhood is used, so foreground edges keep their own history.
// - The history is clipped (YCoCg) into the current frame's 3x3 variance box, which bounds
//   ghosting of moving objects when the reprojection is wrong - there are no per-object motion
//   vectors, camera reprojection only - and the blend is luminance weighted.
// - Output 0 goes back into the composite target (so the resolve and present pick it up like the
//   console's frame), output 1 is the new history. A copy of the composite output is passed as
//   the current frame's colour (a render target cannot be sampled while it is bound).
//
// Push constants (SharedConstants root descriptor, see TaaConstants in xenos_bridge.inl):
// matrices as 4 rows in the row-vector convention clip = p.x*m0 + p.y*m1 + p.z*m2 + m3 (the same
// convention the scene draw clip-bounds debug log uses for c8-c11).

#include "../../../../tools/XenosRecomp/XenosRecomp/shader_common.h"

#ifdef __spirv__

#define g_InvCurViewProj(INDEX) vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + (INDEX) * 16, 0x10)
#define g_PrevViewProj(INDEX) vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 64 + (INDEX) * 16, 0x10)
#define g_CurXScale vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 128)
#define g_CurZScale vk::RawBufferLoad<float2>(g_PushConstants.SharedConstants + 144)
#define g_ClipGamma vk::RawBufferLoad<float>(g_PushConstants.SharedConstants + 152)
#define g_UnionFrames vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 156)   // previous snapshots in the box
#define g_PrevXScale vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 160)
#define g_HalfPixel vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 176)  // xy: current, zw: previous frame
#define g_Params vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 192)     // x: renderScale, y: historyBlend, z: velocityReject, w: flags
#define g_Size vk::RawBufferLoad<int2>(g_PushConstants.SharedConstants + 208)          // width/height
#define g_Jitter vk::RawBufferLoad<float2>(g_PushConstants.SharedConstants + 216)      // this frame's jitter, guest pixels
#define g_Descriptors vk::RawBufferLoad<uint3>(g_PushConstants.SharedConstants + 224)   // x: current, y: depth, z: history
#define g_StencilDescriptor vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 236) // the game's material flags
#define g_Previous vk::RawBufferLoad<uint3>(g_PushConstants.SharedConstants + 240)      // the last three frames' snapshots
#define g_DynamicBlend vk::RawBufferLoad<float>(g_PushConstants.SharedConstants + 252)  // history weight cap on characters/vehicles

#else

cbuffer SharedConstants : register(b2, space4)
{
    float4 g_InvCurViewProjRows[4] : packoffset(c0);
    float4 g_PrevViewProjRows[4] : packoffset(c4);
    float4 g_CurXScale : packoffset(c8);   // xScale, xOffset, yScale, yOffset (guest pixels)
    float2 g_CurZScale : packoffset(c9);   // zScale, zOffset
    float g_ClipGamma : packoffset(c9.z);  // variance box half-width in sigmas
    uint g_UnionFrames : packoffset(c9.w); // previous snapshots in the clip box (0-3, camera still)
    float4 g_PrevXScale : packoffset(c10);
    float4 g_HalfPixel : packoffset(c11);
    float4 g_Params : packoffset(c12);
    int2 g_Size : packoffset(c13);
    float2 g_Jitter : packoffset(c13.z);
    uint3 g_Descriptors : packoffset(c14);
    uint g_StencilDescriptor : packoffset(c14.w); // stencil view of the depth: the game's material flags
    uint3 g_Previous : packoffset(c15);    // the last three frames' snapshots, newest first
    float g_DynamicBlend : packoffset(c15.w); // history weight cap on characters and vehicles (< 0: off)
};

#define g_InvCurViewProj(INDEX) g_InvCurViewProjRows[INDEX]
#define g_PrevViewProj(INDEX) g_PrevViewProjRows[INDEX]

#endif

// The stencil view of the scene depth (the same binding as the float heap, as in xenos_depth_to_color_ps).
[[vk::binding(0, 0)]] Texture2D<uint4> g_UintTexture2DDescriptorHeap[] : register(t0, space6);

#define TAA_FLAG_RESET 1
#define TAA_FLAG_DEBUG_VIEW 2
#define TAA_FLAG_DEBUG_MOTION 4

struct PSOutput
{
    float4 color : SV_Target0;   // back into the composite target
    float4 history : SV_Target1; // the new history
};

// p is homogeneous: the unprojected point has w != 1 (the inverse of a projection), so the
// translation row is weighted by p.w, not added once.
float4 ApplyRows(float4 p, float4 m0, float4 m1, float4 m2, float4 m3)
{
    return p.x * m0 + p.y * m1 + p.z * m2 + p.w * m3;
}

float3 RgbToYCoCg(float3 c)
{
    return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25)));
}

float3 YCoCgToRgb(float3 c)
{
    return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z);
}

// Catmull-Rom over the 4x4 texels around px (manual loads, no sampler descriptor needed): keeps the
// history sharp where a bilinear tap would soften it a little more with every reprojected frame.
// px is a pixel index (texel centres at integers; Reproject returns that), so a still camera
// reads each texel exactly - a further -0.5 here sampled between texels every frame, which
// blurred the history and walked it half a pixel per frame.
float3 SampleHistory(Texture2D<float4> history, float2 px, int2 maxP)
{
    const float2 b = floor(px);
    const float2 f = px - b;
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const float2 w3 = f * f * (-0.5 + 0.5 * f);
    const float wx[4] = { w0.x, w1.x, w2.x, w3.x };
    const float wy[4] = { w0.y, w1.y, w2.y, w3.y };
    float3 sum = 0.0;
    [unroll]
    for (int y = 0; y < 4; y++)
    {
        [unroll]
        for (int x = 0; x < 4; x++)
        {
            const int2 t = clamp(int2(b) + int2(x - 1, y - 1), int2(0, 0), maxP);
            sum += history.Load(int3(t, 0)).rgb * (wx[x] * wy[y]);
        }
    }
    return max(sum, 0.0);
}

// Clips the history colour towards the neighbourhood mean until it lies in the box (Playdead's
// clip, YCoCg): unlike a per-channel clamp it keeps the colour's hue, and the box is the
// variance box (mean +- gamma sigma, inside min/max), tighter where the neighbourhood is flat and
// wide enough on sub-pixel detail that shows in only some jitter phases.
float3 ClipToBox(float3 history, float3 lo, float3 hi)
{
    const float3 center = 0.5 * (hi + lo);
    const float3 extent = max(0.5 * (hi - lo), 1e-5);
    const float3 offset = history - center;
    const float3 units = abs(offset / extent);
    const float maxUnit = max(units.x, max(units.y, units.z));
    return maxUnit > 1.0 ? center + offset / maxUnit : history;
}

// Composite pixel -> its position in the previous frame (host pixels), from its depth.
float2 Reproject(int2 p, float d)
{
    // Surface pixel -> clip position of this frame's draw. The translated shaders also shift
    // oPos by the D3D9 half-pixel offset (in NDC), the same constant every frame: undo it on
    // the way in and re-apply it on the way out, or the history is sampled half a pixel off.
    const float2 guest = (float2(p) + 0.5) / g_Params.x;
    const float2 ndc = float2(guest.x - g_CurXScale.y, guest.y - g_CurXScale.w) / float2(g_CurXScale.x, g_CurXScale.z) - g_HalfPixel.xy;
    const float zOverW = (d - g_CurZScale.y) / g_CurZScale.x;

    const float4 world = ApplyRows(float4(ndc, zOverW, 1.0),
        g_InvCurViewProj(0), g_InvCurViewProj(1), g_InvCurViewProj(2), g_InvCurViewProj(3));
    const float4 prevClip = ApplyRows(world,
        g_PrevViewProj(0), g_PrevViewProj(1), g_PrevViewProj(2), g_PrevViewProj(3));

    const float2 prevNdc = prevClip.xy / max(prevClip.w, 1e-6);
    const float2 prevGuest = float2(g_PrevXScale.y, g_PrevXScale.w) + (prevNdc + g_HalfPixel.zw) * float2(g_PrevXScale.x, g_PrevXScale.z);
    return prevGuest * g_Params.x - 0.5;
}

PSOutput shaderMain(in float4 position : SV_Position)
{
    Texture2D<float4> current = g_Texture2DDescriptorHeap[g_Descriptors.x];
    Texture2D<float4> depth = g_Texture2DDescriptorHeap[g_Descriptors.y];
    Texture2D<float4> history = g_Texture2DDescriptorHeap[g_Descriptors.z];

    const int2 p = int2(position.xy);
    const int2 maxP = g_Size.xy - int2(1, 1);
    Texture2D<uint4> stencil = g_UintTexture2DDescriptorHeap[g_StencilDescriptor];

    // One pass over the 3x3 around p (each texel loaded once) for the jitter filter, the colour
    // statistics, the nearest depth and the stencil flags (the pass only shades inside g_Size).
    //
    // The current frame drew everything shifted by the jitter: pixel p shows the scene at p - j.
    // Its unjittered value is rebuilt from the 3x3 around p + j, weighted by distance
    // (exp(-2.29 d^2), the Blackman-Harris fit of Karis' TAA). Without this, wherever the history
    // is rejected or weighs little - moving cars and characters (camera reprojection only),
    // disocclusions - the output is the jittered frame itself and shakes by up to half a pixel
    // through the Halton pattern. Where the history holds, the raw sample is blended instead:
    // the phases average out there anyway, and the filter would soften the still image (mean
    // Laplacian 1.99 -> 1.72 on the spawn view, 2.88 without TAA).
    //
    // The neighbourhood's colour statistics (YCoCg) and its nearest depth: the motion of the
    // nearest sample is used for the whole 3x3, so a foreground edge brings its own history
    // along instead of the background's. GTA IV's depth is reversed (far = 0): nearest = max.
    const float2 jitter = g_Jitter * g_Params.x;
    float4 curRaw = 0.0;
    float4 curSum = 0.0;
    float curWeight = 0.0;
    float3 m1 = 0.0, m2 = 0.0;
    float3 lo = 1e9, hi = -1e9;
    float nearest = -1.0;
    int2 nearestP = p;
    bool dynamic = false;
    [unroll]
    for (int y = -1; y <= 1; y++)
    {
        [unroll]
        for (int x = -1; x <= 1; x++)
        {
            const int2 q = clamp(p + int2(x, y), int2(0, 0), maxP);
            const float4 sample = current.Load(int3(q, 0));
            if (x == 0 && y == 0)
                curRaw = sample;
            const float2 d = float2(x, y) - jitter;
            const float w = exp(-2.29 * dot(d, d));
            curSum += sample * w;
            curWeight += w;
            const float3 c = RgbToYCoCg(sample.rgb);
            m1 += c;
            m2 += c * c;
            lo = min(lo, c);
            hi = max(hi, c);
            const float depthValue = depth.Load(int3(q, 0)).r;
            dynamic = dynamic || (stencil.Load(int3(q, 0)).r & 3) != 0;
            if (depthValue > nearest)
            {
                nearest = depthValue;
                nearestP = q;
            }
        }
    }
    const float4 curFiltered = float4(max(curSum.rgb / curWeight, 0.0), curRaw.a);

    PSOutput output;
    output.color = curFiltered;
    output.history = float4(curFiltered.rgb, 0.0); // alpha: a character or vehicle was here (see below)

    const uint flags = uint(g_Params.w);
    bool used = false;
    if ((flags & TAA_FLAG_RESET) == 0 && all(p >= int2(0, 0)) && all(p < g_Size.xy))
    {
        const float2 prevPx = Reproject(nearestP, nearest) + float2(p - nearestP);

        // Camera reprojection only: above a velocity threshold the history is not trusted.
        const float velocity = length(float2(p) - prevPx);
        if ((flags & TAA_FLAG_DEBUG_MOTION) != 0)
        {
            // Debug view (live file taa = 3): red/green = the reprojection offset in x/y (0.5 =
            // none, 0 / 1 = -4 / +4 pixels), blue = the reprojected position lies on screen.
            const float4 v = float4(saturate((prevPx - float2(p)) / 8.0 + 0.5),
                all(prevPx > float2(-1.0, -1.0)) && all(prevPx < float2(g_Size.xy)) ? 1.0 : 0.0, 1.0);
            output.color = float4(v.rgb, 1.0);
            return output;
        }
        if (velocity < g_Params.z && all(prevPx > float2(-1.0, -1.0)) && all(prevPx < float2(g_Size.xy)))
        {
            const float3 mean = m1 / 9.0;
            const float3 sigma = sqrt(max(m2 / 9.0 - mean * mean, 0.0));
            const float3 boxLo = max(lo, mean - g_ClipGamma * sigma);
            const float3 boxHi = min(hi, mean + g_ClipGamma * sigma);
            const float3 curRawY = RgbToYCoCg(curRaw.rgb);
            const float3 histRaw = RgbToYCoCg(SampleHistory(history, prevPx, maxP));
            const float3 clipLo = min(boxLo, curRawY), clipHi = max(boxHi, curRawY);

            // Sub-pixel detail against a bright background (fire escapes and beams against the
            // sky): in some jitter phases no sample of the 3x3 hits the line, the box holds only
            // the background, and the clip pulls the accumulated average down to it; the next
            // phases pull it back up, so the output follows the phase cycle - the shimmer. With
            // the camera still, the box also spans the 3x3 of the previous frames' snapshots
            // (g_UnionFrames of them): a line this phase misses was hit by one of the last three,
            // so its average stays, and a character that moves keeps its old colours allowed for
            // three frames at most. (A clip distance learned over ~2 s did the first part too, but
            // a character's swaying edges trained it just like the jitter does: trails that took
            // ~40 frames to fade.) Moving, the snapshots no longer line up with this frame.
            // Characters and vehicles (the game's G-buffer stencil: bit 0 pedestrian, bit 1 vehicle;
            // its own motion blur reads the same flags) move on their own, which the camera
            // reprojection cannot follow: their history is last frame's pose. Clipped into the 3x3
            // box it survives wherever old and new colours are alike (an arm over the jacket, the
            // jacket's edge over a similar wall) and faded at the still-scene rate: the smear of
            // Niko's idle animation. Where the 3x3 holds such a pixel now, or did last frame (the
            // history's alpha; the background a character just left), the union is off and the
            // history weight is capped at g_DynamicBlend.
            const bool wasDynamic = history.Load(int3(clamp(int2(round(prevPx)), int2(0, 0), maxP), 0)).a > 0.5;
            const bool moving = g_DynamicBlend >= 0.0 && (dynamic || wasDynamic);

            float3 unionLo = clipLo, unionHi = clipHi;
            if (velocity < 0.5 && !moving)
            {
                const int2 q0 = clamp(int2(round(prevPx)), int2(0, 0), maxP);
                [unroll]
                for (uint k = 0; k < 3; k++)
                {
                    if (k < g_UnionFrames)
                    {
                        Texture2D<float4> previous = g_Texture2DDescriptorHeap[k == 0 ? g_Previous.x : k == 1 ? g_Previous.y : g_Previous.z];
                        [unroll]
                        for (int y = -1; y <= 1; y++)
                        {
                            [unroll]
                            for (int x = -1; x <= 1; x++)
                            {
                                const float3 c = RgbToYCoCg(previous.Load(int3(clamp(q0 + int2(x, y), int2(0, 0), maxP), 0)).rgb);
                                unionLo = min(unionLo, c);
                                unionHi = max(unionHi, c);
                            }
                        }
                    }
                }
            }
            const float3 hist = ClipToBox(histRaw, unionLo, unionHi);

            // History weight: g_Params.y (0.97) where the scene holds still and the history fits
            // the box, so what changes with the jitter phase by design - dithered alpha-to-mask
            // fringes, sub-pixel detail - averages instead of fizzing at the current frame's
            // share; down to 0.88 with one pixel of motion or a clipped (disoccluded, changed)
            // history, so moving content does not ghost.
            const float clipped = saturate(length(hist - histRaw) / max(length(unionHi - unionLo) * 0.5, 1e-4));
            const float weak = moving ? 1.0 : saturate(max(velocity, clipped));
            const float blend = moving ? min(g_Params.y, g_DynamicBlend) : lerp(g_Params.y, min(g_Params.y, 0.88), weak);
            const float3 curY = lerp(curRawY, RgbToYCoCg(curFiltered.rgb), weak);

            // Luminance-weighted blend (Karis): a single bright sample cannot dominate the
            // average, which is what makes thin highlights flicker through the jitter phases.
            const float wCur = (1.0 - blend) / (1.0 + max(curY.x, 0.0));
            const float wHist = blend / (1.0 + max(hist.x, 0.0));
            const float3 blended = (curY * wCur + hist * wHist) / (wCur + wHist);
            output.color = float4(max(YCoCgToRgb(blended), 0.0), curRaw.a);
            output.history = float4(output.color.rgb, dynamic ? 1.0 : 0.0);
            used = true;
        }
    }

    // Debug view (live file taa = 2): green where the history was used, red where it was not.
    if ((flags & TAA_FLAG_DEBUG_VIEW) != 0)
        output.color.rgb = lerp(output.color.rgb, used ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0), 0.35);

    return output;
}
