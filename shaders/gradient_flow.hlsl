// name: Gradient Flow
// Soft, slowly drifting color gradient (cheap domain-warped sines).
//
// Available from the LiteWall prelude:
//   float  iTime        seconds since the wallpaper started (pauses with it)
//   float2 iResolution  render target size in pixels
//   float2 iOffset      top-left of this monitor on the virtual desktop
// Implement: float4 mainImage(float2 fragCoord)  (origin bottom-left)

float3 palette(float t)
{
    // Calm blue -> violet -> teal palette.
    float3 a = float3(0.50, 0.45, 0.60);
    float3 b = float3(0.30, 0.25, 0.30);
    float3 c = float3(1.00, 1.00, 1.00);
    float3 d = float3(0.00, 0.15, 0.30);
    return a + b * cos(6.28318 * (c * t + d));
}

float4 mainImage(float2 fragCoord)
{
    float2 uv = fragCoord / iResolution.y;
    float t = iTime * 0.05;

    // Two cheap warp steps give an organic, flowing look.
    float2 p = uv * 1.6;
    p += 0.35 * float2(sin(p.y * 1.7 + t * 3.0), cos(p.x * 1.3 - t * 2.0));
    p += 0.25 * float2(sin(p.y * 2.3 - t * 1.7), cos(p.x * 2.9 + t * 2.3));

    float v = 0.5 + 0.5 * sin(p.x * 1.2 + p.y * 0.9 + t * 4.0);
    float3 col = palette(v * 0.6 + t * 0.5);

    // Gentle vignette.
    float2 q = fragCoord / iResolution - 0.5;
    col *= 1.0 - 0.35 * dot(q, q);
    return float4(col, 1.0);
}
