// Veyra-AMD, VEYRA_AMD_ZONE_DEBUG=1: tints the real output frame where the motion field is treated as
// "the object" - the thin-grow zone (object blocks + margin, block mask) and/or the centre ellipse of
// VEYRA_AMD_CENTER_ZERO - so the zone can be checked by eye in a live game. Diagnostic only.
Texture2D<float> zoneGrid : register(t0);   // per 8x8 flow block, 0..1 (thin grow), or unused
RWTexture2D<float4> frame : register(u0);   // the enhanced real frame (output format)

cbuffer Constants : register(b0)
{
    uint workW, workH;
    uint gridW, gridH;
    uint mode;                  // bit 0: grid zone, bit 1: centre ellipse
    float rx, ry, feather;      // ellipse half axes and feather as fractions of the frame (width for feather)
    uint flowW, flowH;
    uint pad0, pad1;
};

float ellipseZone(uint2 p)
{
    const float2 c = (float2(p) + 0.5) / float2(workW, workH) - 0.5;
    const float r = length(c / float2(rx, ry));
    if (r <= 1.0) return 1.0;
    const float d = (r - 1.0) * min(rx, ry * float(workH) / float(workW));   // distance outside, in frame widths (approx.)
    return 1.0 - smoothstep(0.0, max(feather, 1e-4), d);
}

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= workW || id.y >= workH) return;
    float w = 0;
    if (mode & 1u)
    {
        const uint2 b = min(uint2(float2(id.xy) * float2(flowW, flowH) / float2(workW, workH)) / 8u, uint2(gridW - 1, gridH - 1));
        w = max(w, zoneGrid[b]);
    }
    if (mode & 2u) w = max(w, ellipseZone(id.xy));
    if (w <= 0) return;
    float4 c = frame[id.xy];
    c.rgb = lerp(c.rgb, c.rgb * float3(1.0, 0.55, 1.0) + float3(0.10, 0.0, 0.10), 0.7 * w);   // magenta tint
    frame[id.xy] = c;
}
