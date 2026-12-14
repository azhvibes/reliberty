#include "copy_common.hlsli"

// Shader resolves (LibertyRecomp's Xenos bridge). Push constant:
//   bits 0-22   source descriptor
//   bit  23     the source is a 7e3 render target (k_2_10_10_10_FLOAT): clamp every sample to
//               [0, 31.875] RGB / [0, 1] alpha like the EDRAM store (host blending can leave it signed)
//   bits 24-26  sample select (0-3 one sample of a 2x2 block, 4 the average of all four; 5, 6, 7:
//               a guest-resolution destination from a surface at scale k = 2, 3, 4, see below)
//   bit  27     1: the source is a 1x surface twice as wide and tall as the 4x MSAA view being
//               resolved (each destination pixel is a 2x2 block), with sample select 5, 6, 7 the
//               average of each 2k x 2k block (post-processing downsamples kept at guest
//               resolution); 0: 1:1 copy, with sample select 5, 6, 7 the average of each k x k
//               block (planar reflections, see GetResolveTexture), with 1, 2, 3 the texel at each
//               guest texel's sample position k * p + k / 2, k = 2, 3, 4 (post-processing reductions)
//   bits 28-31  signed exponent bias (RB_COPY_DEST_INFO): the result is scaled by 2^bias

Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);

float4 LoadSample(Texture2D<float4> source, int2 p, bool clamp7e3)
{
    float4 value = source.Load(int3(p, 0));
    return clamp7e3 ? clamp(value, 0.0, float4(31.875, 31.875, 31.875, 1.0)) : value;
}

float4 shaderMain(in float4 position : SV_Position) : SV_Target
{
    uint pushConstant = g_PushConstants.ResourceDescriptorIndex;
    Texture2D<float4> source = g_Texture2DDescriptorHeap[pushConstant & 0x7FFFFF];
    bool clamp7e3 = ((pushConstant >> 23) & 1) != 0;
    uint select = (pushConstant >> 24) & 7;
    float scale = exp2(float(int(pushConstant) >> 28));
    if (((pushConstant >> 27) & 1) == 0)
    {
        if (select >= 1 && select <= 3)
            return LoadSample(source, int2(position.xy) * int(select + 1) + int(select + 1) / 2, clamp7e3) * scale;
        if (select < 5)
            return LoadSample(source, int2(position.xy), clamp7e3) * scale;
        int k = int(select) - 3;
        float4 sum = 0.0;
        for (int y = 0; y < k; y++)
            for (int x = 0; x < k; x++)
                sum += LoadSample(source, int2(position.xy) * k + int2(x, y), clamp7e3);
        return sum * (scale / float(k * k));
    }
    if (select >= 5)
    {
        int k = (int(select) - 3) * 2;
        float4 sum = 0.0;
        for (int y = 0; y < k; y++)
            for (int x = 0; x < k; x++)
                sum += LoadSample(source, int2(position.xy) * k + int2(x, y), clamp7e3);
        return sum * (scale / float(k * k));
    }
    int2 p = int2(position.xy) * 2;
    if (select < 4)
        return LoadSample(source, p + int2(select & 1, select >> 1), clamp7e3) * scale;
    return (LoadSample(source, p, clamp7e3) + LoadSample(source, p + int2(1, 0), clamp7e3) +
        LoadSample(source, p + int2(0, 1), clamp7e3) + LoadSample(source, p + int2(1, 1), clamp7e3)) * (0.25 * scale);
}
