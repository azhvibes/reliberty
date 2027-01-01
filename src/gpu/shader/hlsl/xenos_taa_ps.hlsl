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
// - This pass reconstructs each pixel's clip position from its depth, takes it to the previous
//   frame's clip space (current inverse times previous matrix, one matrix), and samples the accumulated
//   history at that position (manual bicubic, no sampler state needed). The motion of the
//   nearest depth in the 3x3 neighbourhood is used, so foreground edges keep their own history.
// - The history is clipped (YCoCg) into the current frame's 3x3 variance box, which bounds
//   ghosting of moving objects when the reprojection is wrong - there are no per-object motion
//   vectors, camera reprojection only - and the blend is luminance weighted.
// - Characters and vehicles, which move on their own, are told from the game's material number in the
//   G-buffer's stencil; their history weight is capped. Everywhere else the clip box also spans the
//   last three frames' 3x3, each found by its own reprojection (see below).
// - Each pixel remembers what it showed in every phase of the jitter's last cycle. Where that only
//   repeats (window grids on distant facades flicker with the jitter), the history is not clipped at
//   all; where it does not, something changed, and no older frame's colours are let in. This is
//   also what finds things that move without a material number or a depth of their own: the ad
//   on a taxi's roof, a phone or gun in the hand, muzzle flashes.
// - Output 0 is the new history, output 1 goes back into the composite target (so the resolve and
//   present pick it up like the console's frame), output 2 is this frame's 3x3 box, output 3 the range of values seen. A copy of the composite output is passed as
//   the current frame's colour (a render target cannot be sampled while it is bound).
//
// Push constants (SharedConstants root descriptor, see TaaConstants in xenos_bridge.inl):
// matrices as 4 rows in the row-vector convention clip = p.x*m0 + p.y*m1 + p.z*m2 + m3 (the same
// convention the scene draw clip-bounds debug log uses for c8-c11).

#include "../../../../tools/XenosRecomp/XenosRecomp/shader_common.h"

#ifdef __spirv__

#define g_Reproject(FRAME, INDEX) vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + (FRAME) * 64 + (INDEX) * 16, 0x10)
#define g_CurXScale vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 192)
#define g_CurZScale vk::RawBufferLoad<float2>(g_PushConstants.SharedConstants + 208)
#define g_ClipGamma vk::RawBufferLoad<float>(g_PushConstants.SharedConstants + 216)
#define g_UnionFrames vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 220)   // previous frames in the clip box
#define g_PrevXScale vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 224)
#define g_HalfPixel vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 240)  // xy: current, zw: previous frame
#define g_Params vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 256)     // x: renderScale, y: historyBlend, z: velocityReject, w: flags
#define g_Size vk::RawBufferLoad<int2>(g_PushConstants.SharedConstants + 272)          // width/height
#define g_Jitter vk::RawBufferLoad<float2>(g_PushConstants.SharedConstants + 280)      // this frame's jitter, guest pixels
#define g_Descriptors vk::RawBufferLoad<uint3>(g_PushConstants.SharedConstants + 288)   // x: current, y: depth, z: history
#define g_StencilDescriptor vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 300) // the game's material numbers
#define g_DynamicBlend vk::RawBufferLoad<float>(g_PushConstants.SharedConstants + 316)  // history weight cap on characters/vehicles

#define g_UnionFramesMoving vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 320) // the same with the camera moving
#define g_Sharpen vk::RawBufferLoad<float>(g_PushConstants.SharedConstants + 324) // sharpening of the output, not of the history
#define g_RangeDescriptor vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 328) // what the last cycle showed
#define g_GrainStrength vk::RawBufferLoad<float>(g_PushConstants.SharedConstants + 332) // film grain on the shown image (0: none)
#define g_GrainOffset vk::RawBufferLoad<float2>(g_PushConstants.SharedConstants + 336)
#define g_GrainDescriptors vk::RawBufferLoad<uint2>(g_PushConstants.SharedConstants + 344) // x: the noise, y: the adapted luminance
#define g_GrainColorCorrect vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 352) // ColorCorrect.xyz, gamma
#define g_GrainColorShift vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 368) // ColorShift
#define g_GrainDesaturation vk::RawBufferLoad<float>(g_PushConstants.SharedConstants + 384) // deSatContrastGamma.x
#define g_BoxDescriptors vk::RawBufferLoad<uint3>(g_PushConstants.SharedConstants + 304) // the last three frames' boxes

#else

cbuffer SharedConstants : register(b2, space4)
{
    float4 g_ReprojectRows[12] : packoffset(c0); // this frame's clip space -> that of the frames one, two and three back
    float4 g_CurXScale : packoffset(c12);   // xScale, xOffset, yScale, yOffset (guest pixels)
    float2 g_CurZScale : packoffset(c13);   // zScale, zOffset
    float g_ClipGamma : packoffset(c13.z);  // variance box half-width in sigmas
    uint g_UnionFrames : packoffset(c13.w); // previous frames in the clip box (0-3, camera still)
    float4 g_PrevXScale : packoffset(c14);
    float4 g_HalfPixel : packoffset(c15);
    float4 g_Params : packoffset(c16);
    int2 g_Size : packoffset(c17);
    float2 g_Jitter : packoffset(c17.z);
    uint3 g_Descriptors : packoffset(c18);
    uint g_StencilDescriptor : packoffset(c18.w); // stencil view of the G-buffer's depth: material numbers
    uint3 g_BoxDescriptors : packoffset(c19); // the last three frames' boxes, newest first
    float g_DynamicBlend : packoffset(c19.w); // history weight cap on characters and vehicles (< 0: off)
    uint g_UnionFramesMoving : packoffset(c20); // the same while the camera moves
    float g_Sharpen : packoffset(c20.y); // sharpening of the output, not of the history
    uint g_RangeDescriptor : packoffset(c20.z); // what the last cycle showed
    float g_GrainStrength : packoffset(c20.w); // film grain on the shown image (0: none)
    float2 g_GrainOffset : packoffset(c21);
    uint2 g_GrainDescriptors : packoffset(c21.z); // x: the noise, y: the adapted luminance
    float4 g_GrainColorCorrect : packoffset(c22); // ColorCorrect.xyz, gamma
    float4 g_GrainColorShift : packoffset(c23);
    float g_GrainDesaturation : packoffset(c24); // deSatContrastGamma.x
};

#define g_Reproject(FRAME, INDEX) g_ReprojectRows[(FRAME) * 4 + (INDEX)]

#endif

// The stencil view of the scene depth (the same binding as the float heap, as in xenos_depth_to_color_ps).
[[vk::binding(0, 0)]] Texture2D<uint4> g_UintTexture2DDescriptorHeap[] : register(t0, space6);

#define TAA_FLAG_RESET 1
#define TAA_FLAG_DEBUG_VIEW 2
#define TAA_FLAG_DEBUG_MOTION 4
#define TAA_FLAG_NO_REPEAT 8

// Frames without a change after which a pixel is steady: two cycles of the jitter (the bridge's TaaPhase,
// whose order makes a flash at any steady rate fail the repeat test within them).
#define TAA_STEADY 16
// Frames without a change after which the previous frames' boxes count again (the three of them, and this one).
#define TAA_CALM 4
// The history's weight grows as 1/2, 2/3, 3/4 ... after a change, up to this many frames.
#define TAA_MAX_COUNT 31

struct PSOutput
{
    float4 history : SV_Target0; // the new history; alpha: see HistoryAlpha
    float4 color : SV_Target1;   // back into the composite target
    uint4 box : SV_Target2;      // this pixel's 3x3, for the next frames' clip box (PackBox)
    uint4 range : SV_Target3;    // the 3x3's mean luma in each phase of the jitter's last cycle, two in each channel
};

// The history's alpha: bit 0 where a character or vehicle was, bits 1-5 the frames since the image last
// changed (see the repeat test), bits 6-10 the frames the history holds since it was last clipped.
float HistoryAlpha(bool dynamic, uint calm, uint count)
{
    return float(count * 64 + min(calm, 31) * 2 + (dynamic ? 1 : 0));
}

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

// The composite's last steps (rage_postfx_e2/26-29): from the tone-mapped colour x with the luma
// Y = dot(x, GRAIN_LUMA) to the screen's,
//   2 * ColorCorrect * lerp(Y * shift, lerp(Y, x, desaturation), saturate(Y * shift.w)) * saturate(Y)^(gamma - 1),
// with shift = ColorShift.xyz * ColorShift.w. The grain is a grey added to x, so it changes Y only.
#define GRAIN_LUMA float3(0.2125, 0.7154, 0.0721)

// The film grain of The Lost and Damned on a finished colour: the Y it came from, by Newton's method on
// logarithms (the luma is between two powers of Y, nearly a line there), and the same steps again with the grain.
float3 AddGrain(float3 color, int2 p)
{
    Texture2D<float4> noise = g_Texture2DDescriptorHeap[g_GrainDescriptors.x];
    uint noiseWidth, noiseHeight;
    noise.GetDimensions(noiseWidth, noiseHeight);
    const int2 noiseSize = int2(noiseWidth, noiseHeight);
    const float2 uv = frac((float2(p) + 0.5) / float2(g_Size.xy) * float2(3.2, 1.8) + g_GrainOffset);
    const float2 texel = uv * float2(noiseSize) - 0.5;
    const int2 t = int2(floor(texel));
    const float2 f = texel - float2(t);
    const int2 a = (t + noiseSize) % noiseSize, b = (t + 1) % noiseSize;
    const float n = lerp(lerp(noise.Load(int3(a, 0)).z, noise.Load(int3(b.x, a.y, 0)).z, f.x),
        lerp(noise.Load(int3(a.x, b.y, 0)).z, noise.Load(int3(b, 0)).z, f.x), f.y);
    const float grain = (n - 0.5) * g_GrainStrength / max(g_Texture2DDescriptorHeap[g_GrainDescriptors.y].Load(int3(0, 0, 0)).x, 1e-6);

    const float3 unit = 2.0 * max(g_GrainColorCorrect.xyz, 1e-4);
    const float power = g_GrainColorCorrect.w - 1.0;
    const float3 shift = g_GrainColorShift.xyz * g_GrainColorShift.w;
    const float shiftLuma = dot(shift, GRAIN_LUMA);
    const float3 graded = max(color, 0.0) / unit;
    const float target = max(dot(graded, GRAIN_LUMA), 1e-5);
    float y = target;
    [unroll]
    for (int i = 0; i < 4; i++)
    {
        const float luma = y * lerp(shiftLuma, 1.0, saturate(y * g_GrainColorShift.w)) * pow(saturate(y), power);
        y = clamp(y * pow(target / max(luma, 1e-7), 1.0 / max(1.0 + (y < 1.0 ? power : 0.0), 0.2)), 1e-5, 64.0);
    }
    const float weight = max(saturate(y * g_GrainColorShift.w), 1e-5);
    const float3 chroma = (graded / pow(saturate(y), power) - lerp(y * shift, y.xxx, weight)) / weight;
    const float grainy = max(y + grain, 0.0);
    return max(unit * lerp(grainy * shift, grainy + chroma, saturate(grainy * g_GrainColorShift.w)) * pow(max(saturate(grainy), 1e-6), power), 0.0);
}

// Bicubic (cardinal spline) over the 4x4 texels around px (manual loads, no sampler descriptor
// needed): keeps the history sharp where a bilinear tap would soften it a little more with every
// reprojected frame. The tangent scale is 0.75, sharper than Catmull-Rom's 0.5: in motion the
// history is resampled every frame, and with 0.5 a moving image kept 65-75 % of the reference's
// Laplacian energy (docs/engine-notes.md). The result is held inside the 2x2 texels around px, so
// the stronger lobes don't ring. At a texel centre the kernel is that texel: a still camera reads
// the history exactly. px is a pixel index (texel centres at integers; Reproject returns that) - a
// further -0.5 here sampled between texels every frame, which blurred the history and walked it
// half a pixel per frame.
//
// blurred: the same texels under a cubic B-spline, for the output's sharpening (see below);
// lumaRange: their lowest and highest luma.
float3 SampleHistory(Texture2D<float4> history, float2 px, int2 maxP, out float3 blurred, out float2 lumaRange)
{
    const float2 b = floor(px);
    const float2 f = px - b;
    const float c = 0.75;
    const float2 w0 = c * f * (-1.0 + f * (2.0 - f));
    const float2 w1 = 1.0 + f * f * ((c - 3.0) + (2.0 - c) * f);
    const float2 w2 = f * (c + f * ((3.0 - 2.0 * c) + (c - 2.0) * f));
    const float2 w3 = c * f * f * (f - 1.0);
    const float wx[4] = { w0.x, w1.x, w2.x, w3.x };
    const float wy[4] = { w0.y, w1.y, w2.y, w3.y };
    const float2 g = 1.0 - f;
    const float2 b0 = g * g * g / 6.0, b1 = (4.0 + f * f * (3.0 * f - 6.0)) / 6.0;
    const float2 b2 = (4.0 + g * g * (3.0 * g - 6.0)) / 6.0, b3 = f * f * f / 6.0;
    const float bx[4] = { b0.x, b1.x, b2.x, b3.x };
    const float by[4] = { b0.y, b1.y, b2.y, b3.y };
    float3 sum = 0.0, blurSum = 0.0;
    float weight = 0.0, blurWeight = 0.0;
    float3 lo = 1e9, hi = -1e9;
    lumaRange = float2(1e9, -1e9);
    [unroll]
    for (int y = 0; y < 4; y++)
    {
        [unroll]
        for (int x = 0; x < 4; x++)
        {
            // The corners' weights are products of two small lobes: left out, and the sum normalized.
            if ((x == 0 || x == 3) && (y == 0 || y == 3))
                continue;
            const int2 t = clamp(int2(b) + int2(x - 1, y - 1), int2(0, 0), maxP);
            const float3 texel = history.Load(int3(t, 0)).rgb;
            sum += texel * (wx[x] * wy[y]);
            weight += wx[x] * wy[y];
            blurSum += texel * (bx[x] * by[y]);
            blurWeight += bx[x] * by[y];
            const float luma = dot(texel, float3(0.25, 0.5, 0.25));
            lumaRange = float2(min(lumaRange.x, luma), max(lumaRange.y, luma));
            if ((x == 1 || x == 2) && (y == 1 || y == 2))
            {
                lo = min(lo, texel);
                hi = max(hi, texel);
            }
        }
    }
    blurred = blurSum / blurWeight;
    return clamp(sum / weight, lo, hi);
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

// The game's material number (stencil bits 0-2 of the G-buffer): 1 pedestrian, 2 vehicle, 3 foliage,
// 4 ground, 0 everything else (bit 7: the player, bit 3: interiors).
bool MovesOnItsOwn(uint stencil)
{
    const uint material = stencil & 7;
    return material == 1 || material == 2;
}

// Composite pixel -> clip position of this frame's draw, from its depth.
float4 ClipPosition(int2 p, float d)
{
    // The translated shaders also shift oPos by the D3D9 half-pixel offset (in NDC), the same
    // constant every frame: undo it on the way in and re-apply it on the way out, or the history is
    // sampled half a pixel off.
    const float2 guest = (float2(p) + 0.5) / g_Params.x;
    const float2 ndc = float2(guest.x - g_CurXScale.y, guest.y - g_CurXScale.w) / float2(g_CurXScale.x, g_CurXScale.z) - g_HalfPixel.xy;
    return float4(ndc, (d - g_CurZScale.y) / g_CurZScale.x, 1.0);
}

// A previous frame's clip position -> pixel index there (host pixels). The frames of one history
// share the viewport (the pass starts over when it changes).
float2 PreviousPixel(float4 clip)
{
    const float2 ndc = clip.xy / max(clip.w, 1e-6);
    const float2 guest = float2(g_PrevXScale.y, g_PrevXScale.w) + (ndc + g_HalfPixel.zw) * float2(g_PrevXScale.x, g_PrevXScale.z);
    return guest * g_Params.x - 0.5;
}

// A pixel's 3x3 in 64 bits: the colour box (YCoCg, 8 bits a value, rounded outwards), the nearest
// depth (a positive half float without its last 3 bits, 0.8 %) and which of the nine has it.
uint4 PackBox(float3 lo, float3 hi, float depth, int2 offset)
{
    const float3 bias = float3(0.0, 0.5, 0.5); // chroma is signed
    const uint3 l = uint3(floor(saturate(lo + bias) * 255.0));
    const uint3 h = uint3(ceil(saturate(hi + bias) * 255.0));
    return uint4(l | (h << 8), ((f32tof16(max(depth, 0.0)) >> 3) << 4) | uint((offset.y + 1) * 3 + offset.x + 1));
}

void UnpackBox(uint4 box, out float3 lo, out float3 hi, out float depth, out int2 offset)
{
    const float3 bias = float3(0.0, 0.5, 0.5);
    lo = float3(box.xyz & 0xFF) / 255.0 - bias;
    hi = float3(box.xyz >> 8) / 255.0 - bias;
    depth = f16tof32((box.w >> 4) << 3);
    const int index = int(box.w & 0xF);
    offset = int2(index % 3, index / 3) - 1;
}

// This frame's clip position -> that in the frame k + 1 back (the frame of box k). One matrix, composed
// in double precision by the bridge: through the world position, in single precision, a still camera's
// history was read up to 0.01 pixels off every frame.
float4 Reproject(uint k, float4 clip)
{
    return ApplyRows(clip, g_Reproject(k, 0), g_Reproject(k, 1), g_Reproject(k, 2), g_Reproject(k, 3));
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
    const float3 dx = float3(-1.0, 0.0, 1.0) - jitter.x, dy = float3(-1.0, 0.0, 1.0) - jitter.y;
    const float3 wideX = exp(-2.29 * dx * dx), wideY = exp(-2.29 * dy * dy);
    const float3 tightX = exp(-4.0 * dx * dx), tightY = exp(-4.0 * dy * dy);
    float4 curRaw = 0.0;
    float4 curSum = 0.0, curSumTight = 0.0;
    float curWeight = 0.0, curWeightTight = 0.0;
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
            const float w = wideX[x + 1] * wideY[y + 1];
            curSum += sample * w;
            curWeight += w;
            // The same with a tighter kernel, for a moving image (see curFiltered).
            const float tight = tightX[x + 1] * tightY[y + 1];
            curSumTight += sample * tight;
            curWeightTight += tight;
            const float3 c = RgbToYCoCg(sample.rgb);
            m1 += c;
            m2 += c * c;
            lo = min(lo, c);
            hi = max(hi, c);
            const float depthValue = depth.Load(int3(q, 0)).r;
            if (depthValue > nearest)
            {
                nearest = depthValue;
                nearestP = q;
            }
        }
    }
    // A character or vehicle here, or its outline: the nearest of the 3x3 belongs to it then (all
    // nine stencil texels were a third of the pass's time).
    if (g_DynamicBlend >= 0.0)
        dynamic = MovesOnItsOwn(stencil.Load(int3(p, 0)).r) || (any(nearestP != p) && MovesOnItsOwn(stencil.Load(int3(nearestP, 0)).r));
    float4 curFiltered = float4(max(curSum.rgb / curWeight, 0.0), curRaw.a);

    PSOutput output;
    // Without a depth where something moves on its own: the next frames only take a box for the
    // nearer surface in it (see below), and that one will have moved on.
    output.box = PackBox(lo, hi, dynamic ? 0.0 : nearest, nearestP - p);
    output.color = curFiltered;
    output.history = float4(curFiltered.rgb, 0.0);
    const float3 mean = m1 / 9.0;
    const uint meanLuma = uint(saturate(mean.x) * 255.0 + 0.5);
    output.range = meanLuma * 257; // nothing seen before this frame: the same in every phase

    const uint flags = uint(g_Params.w);
    bool used = false;
    if ((flags & TAA_FLAG_RESET) == 0 && all(p >= int2(0, 0)) && all(p < g_Size.xy))
    {
        const float4 clipPosition = ClipPosition(nearestP, nearest);
        const float2 prevPx = PreviousPixel(Reproject(0, clipPosition)) + float2(p - nearestP);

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
        // From one pixel of motion on, the tighter kernel: every new sample goes through the filter
        // there, and the wide one softened the moving image. Still, the wide one is steadier.
        curFiltered.rgb = lerp(curFiltered.rgb, max(curSumTight.rgb / curWeightTight, 0.0), saturate(velocity));
        output.color = curFiltered;
        output.history = float4(curFiltered.rgb, 0.0);
        if (velocity < g_Params.z && all(prevPx > float2(-1.0, -1.0)) && all(prevPx < float2(g_Size.xy)))
        {
            const float3 sigma = sqrt(max(m2 / 9.0 - mean * mean, 0.0));
            const float3 boxLo = max(lo, mean - g_ClipGamma * sigma);
            const float3 boxHi = min(hi, mean + g_ClipGamma * sigma);
            const float3 curRawY = RgbToYCoCg(curRaw.rgb);
            float3 histBlurred;
            float2 histLuma;
            const float3 histRaw = RgbToYCoCg(SampleHistory(history, prevPx, maxP, histBlurred, histLuma));
            const float3 clipLo = min(boxLo, curRawY), clipHi = max(boxHi, curRawY);

            // Sub-pixel detail against a bright background (fire escapes and beams against the
            // sky): in some jitter phases no sample of the 3x3 hits the line, the box holds only
            // the background, and the clip pulls the accumulated average down to it; the next
            // phases pull it back up, so the output follows the phase cycle - the shimmer. So the
            // box also spans the 3x3 of the previous frames: a line this phase misses
            // was hit by one of the last ones, so its average stays. (A clip distance learned over
            // ~2 s did the first part too, but a character's swaying edges trained it just like the
            // jitter does: trails that took ~40 frames to fade.) With the camera moving, each
            // box is read where this pixel's world position was in that frame: far wires,
            // poles and railings are exactly what flickers while walking or turning.
            // Only a box with a surface nearer than this pixel counts, which is what a missed line
            // leaves in it. Any box did at first, and what changes without moving geometry stayed
            // for three frames: the shadow and the brake lights' glow under a passing car trailed
            // it in three steps. And none counts where the image changed in the last frames (the
            // repeat test below): a phone in the hand has the material of the scenery.
            // Characters and vehicles (MovesOnItsOwn; the game's own motion blur reads the
            // same stencil) move on their own, which the camera
            // reprojection cannot follow: their history is last frame's pose. Clipped into the 3x3
            // box it survives wherever old and new colours are alike (an arm over the jacket, the
            // jacket's edge over a similar wall) and faded at the still-scene rate: the smear of
            // Niko's idle animation. Where the 3x3 holds such a pixel now, or did last frame (the
            // history's alpha; the background a character just left), the union is off and the
            // history weight is capped at g_DynamicBlend.
            const int2 previousP = clamp(int2(round(prevPx)), int2(0, 0), maxP);
            const uint previousAlpha = uint(history.Load(int3(previousP, 0)).a + 0.5);
            const bool wasDynamic = (previousAlpha & 1) != 0;
            bool moving = g_DynamicBlend >= 0.0 && (dynamic || wasDynamic);

            // What the union cannot tell from a change is detail finer than a pixel on the surface
            // itself: the window grids of distant towers hit a light or a dark line depending on the
            // jitter, without anything nearer there, and went through the whole swing every
            // cycle. But they repeat: the mean of the 3x3 is what it was in the same phase one cycle
            // ago. Where that held for two cycles nothing changes here, and the history is taken as
            // it is. Where it does not hold something changed, whatever it is: also what the
            // stencil and the depth do not show, like the see-through ad on a taxi's roof, which has
            // those of the street behind it. (The range of the values over the last two cycles was not
            // enough: automatic fire held it open, and the flash was averaged away, then lingered. So it was
            // with the phases in the same order every cycle: at 60 fps a rifle fires every 8 frames.)
            bool steady = false;
            uint calm = TAA_CALM;
            if ((flags & TAA_FLAG_NO_REPEAT) == 0)
            {
                uint4 seen = g_UintTexture2DDescriptorHeap[g_RangeDescriptor].Load(int3(previousP, 0));
                const uint4 seenLow = seen & 255, seenHigh = seen >> 8;
                const uint4 least = min(seenLow, seenHigh), most = max(seenLow, seenHigh);
                const float swing = float(max(max(most.x, most.y), max(most.z, most.w))) - float(min(min(least.x, least.y), min(least.z, least.w)));
                const uint phase = (flags >> 4) & 7, channel = phase >> 1;
                const uint before = (phase & 1) != 0 ? seenHigh[channel] : seenLow[channel];
                // In motion the pixel comes from between those of the last frames. Capped, or a flash
                // in the last cycle would let the glow around the next one pass.
                const float tolerance = 3.0 + min(0.25 * swing, 8.0) + 0.5 * saturate(velocity * 2.0) * (hi.x - lo.x) * 255.0;
                calm = abs(float(meanLuma) - float(before)) <= tolerance ? min(((previousAlpha >> 1) & 31) + 1, TAA_STEADY) : 0;
                seen[channel] = (phase & 1) != 0 ? seenLow[channel] + meanLuma * 256 : seenHigh[channel] * 256 + meanLuma;
                output.range = seen;
                // A parked car holds as still as a wall; people never quite do.
                const bool parked = moving && velocity < 0.5 && (stencil.Load(int3(p, 0)).r & 7) == 2;
                steady = calm >= TAA_STEADY && (!moving || parked);
            }
            if (steady)
                moving = false;

            float3 unionLo = clipLo, unionHi = clipHi;
            // The union only widens the box: where the history fits this frame's already, it would
            // change nothing (most of the image).
            if (!moving && !steady && calm >= TAA_CALM && (any(histRaw < clipLo) || any(histRaw > clipHi)))
            {
                const bool still = velocity < 0.5;
                const uint unionFrames = still ? g_UnionFrames : min(g_UnionFrames, g_UnionFramesMoving);
                [loop]
                for (uint k = 0; k < unionFrames; k++)
                {
                    const float4 clip = Reproject(k, clipPosition);
                    const float2 previousPx = k == 0 ? prevPx : PreviousPixel(clip) + float2(p - nearestP);
                    const int2 q0 = clamp(int2(round(previousPx)), int2(0, 0), maxP);
                    float3 frameLo, frameHi;
                    float occluder; // the nearest depth there, and where
                    int2 occluderOffset;
                    UnpackBox(g_UintTexture2DDescriptorHeap[k == 0 ? g_BoxDescriptors.x : k == 1 ? g_BoxDescriptors.y : g_BoxDescriptors.z].Load(int3(q0, 0)),
                        frameLo, frameHi, occluder, occluderOffset);
                    // Nothing nearer than this pixel was there: no line was missed.
                    const float expected = clip.z / max(clip.w, 1e-6) * g_CurZScale.x + g_CurZScale.y;
                    if (occluder <= expected * 1.1 + 1e-5)
                        continue;
                    // Something nearer was: a wire this frame's jitter missed, or a pole that has moved on and uncovered this pixel, whose colour
                    // would stay as a ghost beside it. A wire that is still here was, at its own
                    // depth, where it was found; the pole was not. Then the whole box is left
                    // out, and not only its nearer texels, because the game's distance blur spreads a
                    // surface's colour past its depth edge.
                    const float2 here = PreviousPixel(Reproject(k, ClipPosition(p, occluder)));
                    if (length(here - float2(q0 + occluderOffset)) <= 1.5)
                    {
                        unionLo = min(unionLo, frameLo);
                        unionHi = max(unionHi, frameHi);
                    }
                }
            }
            const float3 hist = steady ? histRaw : ClipToBox(histRaw, unionLo, unionHi);

            // History weight: g_Params.y (0.97) where the scene holds still and the history fits
            // the box, so what changes with the jitter phase by design - dithered alpha-to-mask
            // fringes, sub-pixel detail - averages instead of fizzing at the current frame's
            // share; down to 0.88 with one pixel of motion or a clipped (disoccluded, changed)
            // history, so moving content does not ghost.
            const float clipped = saturate(length(hist - histRaw) / max(length(unionHi - unionLo) * 0.5, 1e-4));
            const float weak = moving ? 1.0 : saturate(max(velocity, clipped));
            float blend = moving ? min(g_Params.y, g_DynamicBlend) : lerp(g_Params.y, min(g_Params.y, 0.88), weak);
            // A history that was clipped by more than a few levels showed something else: clipping
            // only brings it to the nearest colour of the 3x3, and at the weights above that
            // remainder hung in the air for a while, like smoke behind a car. So the average
            // starts over, and the new frames replace it at once.
            const float changed = moving ? 1.0 : saturate((length(hist - histRaw) * 255.0 - 4.0) / 16.0);
            const uint count = min(uint(float(previousAlpha >> 6) * (1.0 - changed)) + 1, TAA_MAX_COUNT);
            if (count < TAA_MAX_COUNT)
                blend = min(blend, float(count) / float(count + 1));
            const float3 curY = lerp(curRawY, RgbToYCoCg(curFiltered.rgb), weak);

            // Luminance-weighted blend (Karis): a single bright sample cannot dominate the
            // average, which is what makes thin highlights flicker through the jitter phases.
            const float wCur = (1.0 - blend) / (1.0 + max(curY.x, 0.0));
            const float wHist = blend / (1.0 + max(hist.x, 0.0));
            const float3 blended = (curY * wCur + hist * wHist) / (wCur + wHist);
            output.history = float4(max(YCoCgToRgb(blended), 0.0), HistoryAlpha(dynamic, calm, count));

            // The averaged image lacks the edge contrast that aliasing gave it: sharpen what is
            // shown, by the history's own detail (the current frame's would flicker with the
            // jitter). The limit against ringing is the history's as well, its texels around here and a quarter of their range: the clip
            // box jumps with the jitter, and the shown image flickered with it, twice as much as the
            // history did. The history stays as it is, or the sharpening would add up over the frames.
            const float detail = histRaw.x - RgbToYCoCg(histBlurred).x;
            const float amount = g_Sharpen * (1.0 - clipped);
            const float overshoot = 0.25 * (histLuma.y - histLuma.x);
            float3 sharpened = blended;
            sharpened.x = clamp(blended.x + amount * detail, min(max(histLuma.x - overshoot, 0.0), blended.x), max(histLuma.y + overshoot, blended.x));
            output.color = float4(max(YCoCgToRgb(sharpened), 0.0), curRaw.a);
            used = true;
        }
    }

    if (g_GrainStrength != 0.0)
        output.color.rgb = AddGrain(output.color.rgb, p);

    // Debug view (live file taa = 2): green where the history was used, red where it was not.
    if ((flags & TAA_FLAG_DEBUG_VIEW) != 0)
        output.color.rgb = lerp(output.color.rgb, used ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0), 0.35);

    return output;
}
