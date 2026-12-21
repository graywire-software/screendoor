// ScreenDoor DX12 HLSL Video Conversion Shaders
// Supports NV12 (4:2:0 biplanar) and YUY2 (4:2:2 packed) -> RGBA8Unorm
// Selectable BT.709 / BT.601 color matrices and Limited (16-235) / Full (0-255) range.

cbuffer ColorConversionCB : register(b0)
{
    uint g_Width;
    uint g_Height;
    uint g_FullRange;   // 0 = Limited (16-235, HDMI default), 1 = Full (0-255)
    uint g_ColorMatrix; // 0 = BT.709 (HD/HDMI), 1 = BT.601 (SD/Legacy)
    uint g_PackedOrder; // 0 = YUY2 (Y0 U Y1 V), 1 = UYVY (U Y0 V Y1)
    uint3 _pad;
};

static float3 YCbCrToRGB(float y, float cb, float cr, uint fullRange, uint colorMatrix)
{
    float yf, cbf, crf;
    if (fullRange != 0u)
    {
        yf  = y;
        cbf = cb - 128.0f / 255.0f;
        crf = cr - 128.0f / 255.0f;
    }
    else
    {
        yf  = (y  - 16.0f  / 255.0f) * (255.0f / 219.0f);
        cbf = (cb - 128.0f / 255.0f) * (255.0f / 224.0f);
        crf = (cr - 128.0f / 255.0f) * (255.0f / 224.0f);
    }

    float r, g, b;
    if (colorMatrix == 1u)
    {
        // ITU-R BT.601
        r = yf + 1.402f * crf;
        g = yf - 0.344136f * cbf - 0.714136f * crf;
        b = yf + 1.772f * cbf;
    }
    else
    {
        // ITU-R BT.709
        r = yf + 1.5748f * crf;
        g = yf - 0.187324f * cbf - 0.468124f * crf;
        b = yf + 1.8556f * cbf;
    }
    return saturate(float3(r, g, b));
}

Texture2D<float>   g_YPlane    : register(t0);
Texture2D<float2>  g_UVPlane   : register(t1);
RWTexture2D<float4> g_OutRGBA  : register(u0);
SamplerState       g_Linear    : register(s0);

[numthreads(16, 16, 1)]
void ConvertNV12ToRGBA(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= g_Width || dtid.y >= g_Height) return;

    float y = g_YPlane.Load(int3(dtid.xy, 0));
    float2 uv = (float2(dtid.xy) + 0.5f) / float2(g_Width, g_Height);
    float2 cbcr = g_UVPlane.SampleLevel(g_Linear, uv, 0);

    float3 rgb = YCbCrToRGB(y, cbcr.x, cbcr.y, g_FullRange, g_ColorMatrix);
    g_OutRGBA[dtid.xy] = float4(rgb, 1.0f);
}

Texture2D<float4> g_YUY2Packed : register(t0);

[numthreads(16, 16, 1)]
void ConvertYUY2ToRGBA(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= g_Width || dtid.y >= g_Height) return;

    uint pairX = dtid.x >> 1;
    uint maxPairX = (g_Width >> 1) - 1u;
    float4 p0 = g_YUY2Packed.Load(int3(min(pairX, maxPairX), dtid.y, 0));

    bool isOdd = (dtid.x & 1u) != 0u;
    float y, cb, cr;

    if (g_PackedOrder == 0u)
    {
        // YUY2: [Y0, Cb, Y1, Cr]
        y  = isOdd ? p0.b : p0.r;
        cb = p0.g;
        cr = p0.a;
        if (isOdd && pairX < maxPairX)
        {
            float4 p1 = g_YUY2Packed.Load(int3(pairX + 1u, dtid.y, 0));
            cb = 0.5f * (cb + p1.g);
            cr = 0.5f * (cr + p1.a);
        }
    }
    else
    {
        // UYVY: [Cb, Y0, Cr, Y1]
        y  = isOdd ? p0.a : p0.g;
        cb = p0.r;
        cr = p0.b;
        if (isOdd && pairX < maxPairX)
        {
            float4 p1 = g_YUY2Packed.Load(int3(pairX + 1u, dtid.y, 0));
            cb = 0.5f * (cb + p1.r);
            cr = 0.5f * (cr + p1.b);
        }
    }

    float3 rgb = YCbCrToRGB(y, cb, cr, g_FullRange, g_ColorMatrix);
    g_OutRGBA[dtid.xy] = float4(rgb, 1.0f);
}
