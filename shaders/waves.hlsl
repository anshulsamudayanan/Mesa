// name: Gentle Waves
// Layered, softly moving sine waves with a sunset-to-ocean gradient.

float4 mainImage(float2 fragCoord)
{
    float2 uv = fragCoord / iResolution;
    float aspect = iResolution.x / iResolution.y;
    float x = uv.x * aspect;
    float t = iTime * 0.25;

    // Sky gradient.
    float3 col = lerp(float3(0.98, 0.72, 0.55), float3(0.40, 0.45, 0.75), uv.y);

    // Back-to-front wave layers; each nearer layer is darker and lower.
    [unroll]
    for (int i = 0; i < 5; i++)
    {
        float fi = (float)i;
        float baseY = 0.62 - fi * 0.11;
        float amp = 0.025 + fi * 0.008;
        float freq = 2.0 + fi * 0.7;
        float speed = 0.6 + fi * 0.25;
        float h = baseY
                + amp * sin(x * freq + t * speed + fi * 1.3)
                + amp * 0.5 * sin(x * freq * 2.3 - t * speed * 1.4 + fi);

        float3 layerCol = lerp(float3(0.30, 0.50, 0.80), float3(0.04, 0.12, 0.28), fi / 4.0);
        float edge = smoothstep(h + 0.004, h - 0.004, uv.y);   // anti-aliased crest
        float shade = 1.0 - 0.25 * saturate((h - uv.y) * 6.0);  // darker deeper down
        col = lerp(col, layerCol * shade, edge);
    }
    return float4(col, 1.0);
}
