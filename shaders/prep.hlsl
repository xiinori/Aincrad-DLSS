// Prepares the upscaler's (DLSS or FSR) inputs from TSR's UpdateHistory inputs, at render resolution.
//  - colour: scene colour with separate translucency composited on top (what TSR does internally)
//  - motion: UE's encoded dilated velocity decoded to screen-space velocity (DLSS gets the pixel scale)
//  - depth:  copied out of UE's depth-stencil texture into a plain R32_FLOAT texture
//  - reactive (FSR 3): how much of the pixel is separate translucency. Particles and glass have no motion
//    vectors, so FSR 3 is told to rely less on earlier frames there.
#define RS "RootConstants(num32BitConstants=12, b0)," \
           "DescriptorTable(SRV(t0, numDescriptors=4), UAV(u0, numDescriptors=4))"

cbuffer Constants : register(b0)
{
    uint2 ViewMin;          // InputInfo_ViewportMin
    uint2 ViewSize;         // InputInfo_ViewportSize
    int2  TranslucencyOffset;   // TranslucencyPixelPosMin - InputPixelPosMin
    uint  Flags;            // bit0 composite translucency, bit1 gamma velocity encoding, bit2 have depth, bit3 write reactive mask
    uint  Pad0;
    uint2 TranslucencyMax;  // inclusive max pixel of the translucency texture
    uint2 OutShift;         // subtracted from output positions (FSR wants its inputs to start at 0,0)
};

Texture2D<float4> SceneColor      : register(t0);
Texture2D<float4> Translucency    : register(t1);
Texture2D<float2> DilatedVelocity : register(t2);
Texture2D<float>  SceneDepth      : register(t3);

RWTexture2D<float4> OutColor  : register(u0);
RWTexture2D<float2> OutMotion : register(u1);
RWTexture2D<float>  OutDepth  : register(u2);
RWTexture2D<unorm float> OutReactive : register(u3);

float luma(float3 c) { return dot(max(c, 0), float3(0.2126, 0.7152, 0.0722)); }

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= ViewSize))
        return;

    const uint2 p = ViewMin + tid.xy;
    const uint2 o = p - OutShift;
    float reactive = 0;

    float4 c = SceneColor[p];
    if (Flags & 1u)
    {
        const uint2 tp = min(uint2(int2(p) + TranslucencyOffset), TranslucencyMax);
        const float4 t = Translucency[tp];
        // UE separate translucency: rgb premultiplied, a = transmittance (cleared to 0,0,0,1)
        c.rgb = c.rgb * t.a + t.rgb;
        // Covered by alpha blending, or lit up by additive particles. AMD advises staying at 0.9 or below.
        reactive = min(max(1.0 - t.a, luma(t.rgb) / max(luma(c.rgb), 1e-4)), 0.9);
    }
    OutColor[o] = c;

    const float2 enc = DilatedVelocity[p];
    float2 v;
    if (Flags & 2u)
    {
        // Matches TSR's decode in UE 5.3: e = 4.008016*enc - 2.003992, v = e*|e|/2
        const float2 e = enc * 4.008016 - 2.003992;
        v = e * abs(e) * 0.5;
    }
    else
    {
        v = (enc - 32767.0 / 65535.0) / (0.499 * 0.5);
    }
    OutMotion[o] = v;

    OutDepth[o] = (Flags & 4u) ? SceneDepth[p] : 0.0;

    if (Flags & 8u)
        OutReactive[o] = saturate(reactive);
}
