// Keeps the game's own velocity texture for the prep pass. It is copied while TSR's DilateVelocity pass has it
// bound: by the time UpdateHistory runs, the engine may already have reused its memory for something else.
#define RS "RootConstants(num32BitConstants=2, b0), DescriptorTable(SRV(t0, numDescriptors=1), UAV(u0, numDescriptors=1))"

cbuffer Constants : register(b0)
{
    uint2 Size;
};

Texture2D<float4> SceneVelocity : register(t0);
RWTexture2D<unorm float2> OutVelocity : register(u0);

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (all(tid.xy < Size))
        OutVelocity[tid.xy] = SceneVelocity[tid.xy].xy;
}
