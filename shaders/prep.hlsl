// Prepares the upscaler's (DLSS or FSR) inputs from TSR's UpdateHistory inputs, at render resolution.
//  - colour: scene colour with separate translucency composited on top (what TSR does internally)
//  - motion: UE's encoded dilated velocity decoded to screen-space velocity (DLSS gets the pixel scale)
//  - depth:  copied out of UE's depth-stencil texture into a plain R32_FLOAT texture
//  - raw motion (raw_motion=1): the game's own velocity instead of TSR's dilated one, for the upscaler. The game
//    only writes it for things that move by themselves; everywhere else it comes from depth and the camera.
//  - reactive (FSR 3): how much of the pixel is separate translucency. Particles and glass have no motion
//    vectors, so FSR 3 is told to rely less on earlier frames there.
#define RS "RootConstants(num32BitConstants=28, b0)," \
           "DescriptorTable(SRV(t0, numDescriptors=5), UAV(u0, numDescriptors=5))," \
           "UAV(u5)"

cbuffer Constants : register(b0)
{
    uint2 ViewMin;          // InputInfo_ViewportMin
    uint2 ViewSize;         // InputInfo_ViewportSize
    int2  TranslucencyOffset;   // TranslucencyPixelPosMin - InputPixelPosMin
    uint  Flags;            // bit0 composite translucency, bit1 gamma velocity encoding, bit2 have depth, bit3 write reactive mask,
                            // bit4 write raw motion, bit5 collect diagnostics
    uint  Pad0;
    uint2 TranslucencyMax;  // inclusive max pixel of the translucency texture
    uint2 OutShift;         // subtracted from output positions (FSR wants its inputs to start at 0,0)
    float4 ClipToPrevClip[4];   // rows, from UE's View buffer (no jitter in it)
};

Texture2D<float4> SceneColor      : register(t0);
Texture2D<float4> Translucency    : register(t1);
Texture2D<float2> DilatedVelocity : register(t2);
Texture2D<float>  SceneDepth      : register(t3);
Texture2D<float2> RawVelocity     : register(t4);   // copy_velocity.hlsl's

RWTexture2D<float4> OutColor  : register(u0);
RWTexture2D<float2> OutMotion : register(u1);
RWTexture2D<float>  OutDepth  : register(u2);
RWTexture2D<unorm float> OutReactive : register(u3);
RWTexture2D<float2> OutRawMotion : register(u4);
// Counts on every 64th pixel, never reset: pixels, pixels with the game's own velocity, moving pixels, moving
// pixels where raw and dilated motion agree. Away from edges they must, so this shows if the raw motion is right.
RWByteAddressBuffer Counts : register(u5);

float2 decode(float2 enc)
{
    if (Flags & 2u)
    {
        // Matches TSR's decode in UE 5.3: e = 4.008016*enc - 2.003992, v = e*|e|/2
        const float2 e = enc * 4.008016 - 2.003992;
        return e * abs(e) * 0.5;
    }
    return (enc - 32767.0 / 65535.0) / (0.499 * 0.5);
}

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

    const float2 v = decode(DilatedVelocity[p]);
    OutMotion[o] = v;

    const float depth = (Flags & 4u) ? SceneDepth[p] : 0.0;
    OutDepth[o] = depth;

    if (Flags & 16u)
    {
        const float2 enc = RawVelocity[p];
        const bool written = enc.x > 0;   // the game clears it to 0
        float2 raw = v;
        if (written)
            raw = decode(enc);
        else
        {
            const float2 uv = (float2(tid.xy) + 0.5) / float2(ViewSize);
            const float2 screen = float2(uv.x * 2 - 1, 1 - uv.y * 2);
            const float4 prev = screen.x * ClipToPrevClip[0] + screen.y * ClipToPrevClip[1] + depth * ClipToPrevClip[2] + ClipToPrevClip[3];
            if (prev.w > 0)
                raw = screen - prev.xy / prev.w;
        }
        OutRawMotion[o] = raw;

        // Normal gameplay only needs periodic diagnostics. Never change motion output when sampling is off.
        if ((Flags & 32u) && all((tid.xy & 7) == 0))
        {
            const float2 to_pixels = float2(ViewSize) * 0.5;
            const bool moving = length(v * to_pixels) > 0.5;
            uint ignored;
            Counts.InterlockedAdd(0, 1, ignored);
            if (written)
                Counts.InterlockedAdd(4, 1, ignored);
            if (moving)
            {
                Counts.InterlockedAdd(8, 1, ignored);
                if (length((raw - v) * to_pixels) < 0.25)
                    Counts.InterlockedAdd(12, 1, ignored);
            }
        }
    }

    if (Flags & 8u)
        OutReactive[o] = saturate(reactive);
}
