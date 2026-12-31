// Dev builds, live file taa_record (docs/debugging.md): the temporal AA pass's depth and stencil
// inputs in one float target that can be read back (a depth image is not copied to a buffer here).
struct RecordConstants
{
    uint DepthDescriptorIndex;
    uint StencilDescriptorIndex;
};

[[vk::push_constant]] ConstantBuffer<RecordConstants> g_Push : register(b3, space4);

[[vk::binding(0, 0)]] Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);
[[vk::binding(0, 0)]] Texture2D<uint4> g_UintTexture2DDescriptorHeap[] : register(t0, space6);

float2 shaderMain(in float4 position : SV_Position) : SV_Target
{
    const int3 p = int3(position.xy, 0);
    return float2(g_Texture2DDescriptorHeap[g_Push.DepthDescriptorIndex].Load(p).r,
        float(g_UintTexture2DDescriptorHeap[g_Push.StencilDescriptorIndex].Load(p).r));
}
