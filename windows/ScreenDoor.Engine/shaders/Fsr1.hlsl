// Hardware-Agnostic AMD FidelityFX Super Resolution 1.0 (EASU + RCAS)
// Pure HLSL Compute Shaders for DirectX 12 (runs on NVIDIA, AMD, and Intel GPUs).
// Based on the MIT-licensed AMD FidelityFX FSR 1.0 algorithm:
//  - EASU: 12-tap Edge-Adaptive Spatial Upsampling (directional Lanczos-2 with anti-ringing)
//  - RCAS: Robust Contrast-Adaptive Sharpening

cbuffer FsrCB : register(b0)
{
    uint  g_SrcWidth;
    uint  g_SrcHeight;
    uint  g_DstWidth;
    uint  g_DstHeight;
    float g_Sharpness; // 0.0 (no RCAS) .. 1.0 (crisp RCAS)
    float3 _pad;
};

Texture2D<float4>   g_Input  : register(t0);
RWTexture2D<float4> g_Output : register(u0);

static float Luma(float3 rgb)
{
    return rgb.g * 0.5f + (rgb.r * 0.25f + rgb.b * 0.25f);
}

static float3 LoadClamped(int2 p)
{
    int2 clamped = clamp(p, int2(0, 0), int2(int(g_SrcWidth) - 1, int(g_SrcHeight) - 1));
    return g_Input.Load(int3(clamped, 0)).rgb;
}

// Compute directional gradient + length for a 5-tap cross
static void EasuSet(
    inout float2 dir,
    inout float len,
    float2 pp,
    bool biS, bool biT, bool biU, bool biV,
    float lA, float lB, float lC, float lD, float lE)
{
    float w = 0.0f;
    if (biS) w = (1.0f - pp.x) * (1.0f - pp.y);
    if (biT) w = pp.x * (1.0f - pp.y);
    if (biU) w = (1.0f - pp.x) * pp.y;
    if (biV) w = pp.x * pp.y;

    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    lenX = (lenX > 1e-5f) ? rcp(lenX) : 0.0f;
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = saturate(abs(dirX) * lenX);
    lenX *= lenX;
    len += lenX * w;

    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    lenY = (lenY > 1e-5f) ? rcp(lenY) : 0.0f;
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = saturate(abs(dirY) * lenY);
    lenY *= lenY;
    len += lenY * w;
}

// Directional negative-lobe Lanczos-2 tap accumulation
static void EasuTap(
    inout float3 aC,
    inout float aW,
    float2 off,
    float2 dir,
    float2 len2,
    float lob,
    float clp,
    float3 c)
{
    float2 v;
    v.x = (off.x * dir.x) + (off.y * dir.y);
    v.y = (off.x * (-dir.y)) + (off.y * dir.x);
    v *= len2;
    float d2 = min(dot(v, v), clp);

    // Fast Lanczos-2 approximation: (25/16 * (2/5 * d2 - 1)^2 - 9/16) * (lob * d2 - 1)^2
    float wB = 0.4f * d2 - 1.0f;
    float wA = lob * d2 - 1.0f;
    wB *= wB;
    wA *= wA;
    wB = (25.0f / 16.0f) * wB - (9.0f / 16.0f);
    float w = wB * wA;

    aC += c * w;
    aW += w;
}

[numthreads(16, 16, 1)]
void FsrEasuCS(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= g_DstWidth || dtid.y >= g_DstHeight) return;

    float2 scale = float2(g_SrcWidth, g_SrcHeight) / float2(g_DstWidth, g_DstHeight);
    float2 pp = (float2(dtid.xy) + 0.5f) * scale - 0.5f;
    float2 fp = floor(pp);
    pp -= fp;
    int2 base = int2(fp);

    // 12-tap cross-octagon footprint:
    //       b  c
    //    e  f  g  h
    //    i  j  k  l
    //       n  o
    float3 b = LoadClamped(base + int2( 0, -1));
    float3 c = LoadClamped(base + int2( 1, -1));
    float3 e = LoadClamped(base + int2(-1,  0));
    float3 f = LoadClamped(base + int2( 0,  0));
    float3 g = LoadClamped(base + int2( 1,  0));
    float3 h = LoadClamped(base + int2( 2,  0));
    float3 i = LoadClamped(base + int2(-1,  1));
    float3 j = LoadClamped(base + int2( 0,  1));
    float3 k = LoadClamped(base + int2( 1,  1));
    float3 l = LoadClamped(base + int2( 2,  1));
    float3 n = LoadClamped(base + int2( 0,  2));
    float3 o = LoadClamped(base + int2( 1,  2));

    float bL = Luma(b), cL = Luma(c);
    float eL = Luma(e), fL = Luma(f), gL = Luma(g), hL = Luma(h);
    float iL = Luma(i), jL = Luma(j), kL = Luma(k), lL = Luma(l);
    float nL = Luma(n), oL = Luma(o);

    float2 dir = float2(0.0f, 0.0f);
    float len = 0.0f;
    EasuSet(dir, len, pp, true,  false, false, false, bL, eL, fL, gL, jL);
    EasuSet(dir, len, pp, false, true,  false, false, cL, fL, gL, hL, kL);
    EasuSet(dir, len, pp, false, false, true,  false, fL, iL, jL, kL, nL);
    EasuSet(dir, len, pp, false, false, false, true,  gL, jL, kL, lL, oL);

    float dirR = dot(dir, dir);
    bool zro = dirR < (1.0f / 32768.0f);
    dirR = rsqrt(max(dirR, 1.0f / 32768.0f));
    dir = zro ? float2(1.0f, 0.0f) : (dir * dirR);

    len = len * 0.5f;
    len *= len;

    // Stretch kernel along detected edge direction
    float stretch = (dir.x * dir.x + dir.y * dir.y) / max(abs(dir.x), abs(dir.y));
    float2 len2 = float2(1.0f + (stretch - 1.0f) * len, 1.0f - 0.5f * len);
    float lob = 0.5f + ((1.0f / 4.0f - 0.04f) - 0.5f) * len;
    float clp = rcp(lob);

    // Anti-ringing clamp bounds from nearest 2x2 neighborhood
    float3 min4 = min(min(f, g), min(j, k));
    float3 max4 = max(max(f, g), max(j, k));

    float3 aC = float3(0.0f, 0.0f, 0.0f);
    float  aW = 0.0f;
    EasuTap(aC, aW, float2( 0.0f, -1.0f) - pp, dir, len2, lob, clp, b);
    EasuTap(aC, aW, float2( 1.0f, -1.0f) - pp, dir, len2, lob, clp, c);
    EasuTap(aC, aW, float2(-1.0f,  1.0f) - pp, dir, len2, lob, clp, i);
    EasuTap(aC, aW, float2( 0.0f,  1.0f) - pp, dir, len2, lob, clp, j);
    EasuTap(aC, aW, float2( 0.0f,  0.0f) - pp, dir, len2, lob, clp, f);
    EasuTap(aC, aW, float2(-1.0f,  0.0f) - pp, dir, len2, lob, clp, e);
    EasuTap(aC, aW, float2( 1.0f,  1.0f) - pp, dir, len2, lob, clp, k);
    EasuTap(aC, aW, float2( 2.0f,  1.0f) - pp, dir, len2, lob, clp, l);
    EasuTap(aC, aW, float2( 2.0f,  0.0f) - pp, dir, len2, lob, clp, h);
    EasuTap(aC, aW, float2( 1.0f,  0.0f) - pp, dir, len2, lob, clp, g);
    EasuTap(aC, aW, float2( 1.0f,  2.0f) - pp, dir, len2, lob, clp, o);
    EasuTap(aC, aW, float2( 0.0f,  2.0f) - pp, dir, len2, lob, clp, n);

    float3 pix = clamp(aC / max(aW, 1e-5f), min4, max4);
    g_Output[dtid.xy] = float4(saturate(pix), 1.0f);
}

// Robust Contrast-Adaptive Sharpening (RCAS)
[numthreads(16, 16, 1)]
void FsrRcasCS(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= g_DstWidth || dtid.y >= g_DstHeight) return;

    int2 p = int2(dtid.xy);
    int2 maxP = int2(int(g_DstWidth) - 1, int(g_DstHeight) - 1);

    float3 b = g_Input.Load(int3(clamp(p + int2( 0, -1), 0, maxP), 0)).rgb;
    float3 d = g_Input.Load(int3(clamp(p + int2(-1,  0), 0, maxP), 0)).rgb;
    float3 e = g_Input.Load(int3(p, 0)).rgb;
    float3 f = g_Input.Load(int3(clamp(p + int2( 1,  0), 0, maxP), 0)).rgb;
    float3 h = g_Input.Load(int3(clamp(p + int2( 0,  1), 0, maxP), 0)).rgb;

    if (g_Sharpness <= 0.001f)
    {
        g_Output[dtid.xy] = float4(e, 1.0f);
        return;
    }

    float bL = Luma(b), dL = Luma(d), eL = Luma(e), fL = Luma(f), hL = Luma(h);

    // Noise suppression factor
    float nz = 0.25f * (bL + dL + fL + hL) - eL;
    float rangeL = max(max(max(bL, dL), max(fL, hL)), eL) - min(min(min(bL, dL), min(fL, hL)), eL);
    nz = saturate(abs(nz) / max(rangeL, 1e-4f));
    nz = -0.5f * nz + 1.0f;

    // Min/max of 4 cardinal neighbors
    float3 mn4 = min(min(b, d), min(f, h));
    float3 mx4 = max(max(b, d), max(f, h));

    float3 hitMin = min(mn4, e) / max(4.0f * mx4, float3(1e-4f, 1e-4f, 1e-4f));
    float3 hitMax = (1.0f - max(mx4, e)) / max(4.0f * mn4 - 4.0f, float3(-1e-4f, -1e-4f, -1e-4f));
    // Clean lobe limit
    float3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-0.1875f, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0f));

    // Scale by user sharpness (0..1) and noise suppression
    float sharpScale = saturate(g_Sharpness);
    float w = lobe * sharpScale * nz;

    float3 outRGB = (w * (b + d + f + h) + e) * rcp(4.0f * w + 1.0f);
    g_Output[dtid.xy] = float4(saturate(outRGB), 1.0f);
}
