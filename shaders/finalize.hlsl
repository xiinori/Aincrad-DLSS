// Copies the DLSS output into the game's TSR outputs: full size (u0) and, optionally, the half-size
// mip that UE's bloom / eye adaptation reads (u1). Each thread handles one 2x2 block.
// Optional sharpening (DLSS 3.1+ no longer sharpens by itself): AMD FidelityFX RCAS-style
// contrast-adaptive sharpening on a 5-tap cross. The image is HDR scene colour, so it is sharpened
// in a Reinhard-compressed range (x / (1 + x)), which keeps bright highlights from ringing.
#define RS "RootConstants(num32BitConstants=8, b0)," \
           "DescriptorTable(SRV(t0, numDescriptors=1), UAV(u0, numDescriptors=2))"

cbuffer Constants : register(b0)
{
    uint2 OutMin;     // output viewport min in the game's texture
    uint2 OutSize;    // output viewport size
    uint  WriteHalf;  // 1 = also write u1
    float Sharpness;  // 0 = off, 1 = strongest
    uint2 Pad;
};

Texture2D<float4>   DlssOutput : register(t0);
RWTexture2D<float4> GameOut    : register(u0);
RWTexture2D<float4> GameOutHalf: register(u1);

float3 compress(float3 c) { c = max(c, 0); return c / (1.0 + c); }
float3 expand(float3 c) { return c / max(1.0 - c, 1.0 / 65504.0); }

float4 load_clamped(int2 p)
{
    return DlssOutput[clamp(p, int2(0, 0), int2(OutSize) - 1)];
}

float4 sharpen(uint2 p, float4 centre)
{
    const int2 ip = int2(p);
    const float3 b = compress(load_clamped(ip + int2(0, -1)).rgb);
    const float3 d = compress(load_clamped(ip + int2(-1, 0)).rgb);
    const float3 f = compress(load_clamped(ip + int2(1, 0)).rgb);
    const float3 h = compress(load_clamped(ip + int2(0, 1)).rgb);
    const float3 e = compress(centre.rgb);
    const float3 mn = min(min(b, d), min(min(f, h), e));
    const float3 mx = max(max(b, d), max(max(f, h), e));
    // The most negative lobe that keeps the result inside the neighbourhood's range (no halos)
    const float3 hit_min = mn / max(4.0 * mx, 1e-5);
    const float3 hit_max = (1.0 - mx) / min(4.0 * mn - 4.0, -1e-5);
    const float3 lobe3 = max(-hit_min, hit_max);
    float lobe = max(max(lobe3.r, lobe3.g), lobe3.b);
    lobe = max(-0.1875, min(lobe, 0.0)) * Sharpness;   // RCAS limit: 0.25 - 1/16
    const float3 r = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
    return float4(expand(saturate(r)), centre.a);
}

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    const uint2 base = tid.xy * 2;
    if (any(base >= OutSize))
        return;

    float4 sum = 0;
    float n = 0;
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        const uint2 o = uint2(i & 1u, i >> 1);
        const uint2 p = base + o;
        if (all(p < OutSize))
        {
            const float4 c = DlssOutput[p];   // our DLSS output texture is exactly the output viewport
            GameOut[OutMin + p] = Sharpness > 0 ? sharpen(p, c) : c;
            sum += c;
            n += 1;
        }
    }
    if (WriteHalf != 0)
        GameOutHalf[OutMin / 2 + tid.xy] = sum / n;
}
