// GPU-generated 1080p 60fps / 30fps-in-60Hz motion test pattern
// Visually matches ScreenDoor macOS test pattern for testing FSR 1.0 1440p/4K upscaling
// and ONNX DirectML RIFE 30->60 / 60->120 frame interpolation without a console attached.

cbuffer TestPatternCB : register(b0)
{
    uint  g_Width;
    uint  g_Height;
    float g_Time;
    float _pad;
};

RWTexture2D<float4> g_Output : register(u0);

[numthreads(16, 16, 1)]
void GenerateTestPatternCS(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= g_Width || dtid.y >= g_Height) return;

    float2 p = float2(dtid.xy);
    float w = float(g_Width);
    float h = float(g_Height);

    // Deep charcoal background
    float3 col = float3(0.06f, 0.07f, 0.09f);

    // Scrolling perspective/pixel grid
    float scrollX = fmod(g_Time * 240.0f, 80.0f);
    float gx = fmod(p.x - scrollX + 80.0f, 80.0f);
    float gy = fmod(p.y, 80.0f);
    if (gx < 1.5f || gy < 1.5f)
    {
        col = float3(0.16f, 0.19f, 0.25f);
    }

    // Smooth sweeping cyan/white motion bar (top lane)
    float barPeriod = 1.6f;
    float phase = fmod(g_Time, barPeriod) / barPeriod;
    float bar1X = 140.0f + phase * (w - 380.0f);
    if (p.x >= bar1X && p.x <= bar1X + 110.0f && p.y >= 240.0f && p.y <= 500.0f)
    {
        col = float3(0.20f, 0.78f, 0.98f);
        if (p.x >= bar1X + 16.0f && p.x <= bar1X + 94.0f && p.y >= 260.0f && p.y <= 480.0f)
            col = float3(1.0f, 1.0f, 1.0f);
    }

    // Opposing coral/gold motion bar (bottom lane — tests bi-directional RIFE optical flow!)
    float bar2X = (w - 250.0f) - phase * (w - 380.0f);
    if (p.x >= bar2X && p.x <= bar2X + 110.0f && p.y >= 580.0f && p.y <= 800.0f)
    {
        col = float3(0.98f, 0.36f, 0.42f);
        if (p.x >= bar2X + 20.0f && p.x <= bar2X + 90.0f && p.y >= 605.0f && p.y <= 775.0f)
            col = float3(1.0f, 0.85f, 0.32f);
    }

    // Orbiting crisp concentric green rings (tests diagonal edge sharpness for FSR 1440p/4K!)
    float2 center = float2(w * 0.5f + cos(g_Time * 2.4f) * 340.0f,
                           h * 0.5f + sin(g_Time * 2.4f) * 220.0f);
    float dist = length(p - center);
    float outerRing = saturate(1.0f - abs(dist - 64.0f) / 3.5f);
    float innerRing = saturate(1.0f - abs(dist - 34.0f) / 1.8f);
    float ringMask = max(outerRing, innerRing);
    col = lerp(col, float3(0.42f, 0.96f, 0.62f), ringMask);

    // Static corner HUD badge (tests static HUD stability under RIFE frame interpolation!)
    if (p.x >= 60.0f && p.x <= 380.0f && p.y >= 60.0f && p.y <= 136.0f)
    {
        bool border = (p.x < 62.0f || p.x > 378.0f || p.y < 62.0f || p.y > 134.0f);
        col = border ? float3(0.35f, 0.40f, 0.48f) : float3(0.12f, 0.14f, 0.18f);
    }

    g_Output[dtid.xy] = float4(col, 1.0f);
}
