// name: Starfield
// Slow drifting, twinkling stars over a deep night gradient.
// Each layer looks up a single grid cell per pixel, so cost stays constant.

float hash12(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float2 hash22(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.xx + p3.yz) * p3.zy);
}

float starLayer(float2 uv, float scale, float seed)
{
    float2 g = uv * scale;
    float2 cell = floor(g);
    float2 f = frac(g);
    float rnd = hash12(cell + seed);
    if (rnd < 0.82) return 0.0;               // most cells are empty
    float2 pos = 0.2 + 0.6 * hash22(cell + seed * 1.7);
    float d = length(f - pos);
    float size = 0.025 + 0.05 * frac(rnd * 13.7);
    float twinkle = 0.65 + 0.35 * sin(iTime * (0.6 + rnd * 1.5) + rnd * 40.0);
    return smoothstep(size, 0.0, d) * twinkle;
}

float4 mainImage(float2 fragCoord)
{
    float2 uv = (fragCoord + iOffset) / 900.0;   // star density independent of resolution
    float2 drift = float2(iTime * 0.004, iTime * 0.0015);

    float2 v = fragCoord / iResolution;
    float3 col = lerp(float3(0.01, 0.01, 0.04), float3(0.05, 0.03, 0.12), v.y);
    col += float3(0.06, 0.02, 0.08) * (1.0 - abs(v.x - 0.5) * 2.0) * (1.0 - v.y);

    float s = 0.0;
    s += starLayer(uv + drift * 1.0, 22.0, 1.0) * 0.55;
    s += starLayer(uv + drift * 2.0, 14.0, 7.0) * 0.8;
    s += starLayer(uv + drift * 3.5, 8.0, 19.0) * 1.0;

    col += s * float3(0.9, 0.92, 1.0);
    return float4(col, 1.0);
}
