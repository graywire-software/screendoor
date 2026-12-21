// Zero-copy DX12 GPU Tensor Pack/Unpack for ONNX Runtime DirectML (RIFE v4.25 Lite)
// Packs RGBA8 Texture2D directly into NCHW [1, 3, H, W] FP16 or FP32 ID3D12Resource buffer
// and unpacks the DirectML output tensor directly back into an RGBA8 Texture2D.
// Zero CPU readback, hardware-agnostic (NVIDIA / AMD / Intel).

cbuffer TensorPackCB : register(b0)
{
    uint g_SrcWidth;
    uint g_SrcHeight;
    uint g_TensorWidth;  // Multiple of 64 (always even)
    uint g_TensorHeight; // Multiple of 64
    uint g_IsFp16;       // 1 = FP16 packed (2 halves per uint), 0 = FP32
    uint g_ValidWidth;   // Unpadded content width inside tensor (<= g_TensorWidth)
    uint g_ValidHeight;  // Unpadded content height inside tensor (<= g_TensorHeight)
    uint _pad;
};

Texture2D<float4>   g_SrcTex     : register(t0);
SamplerState        g_Linear     : register(s0);
RWByteAddressBuffer g_OutTensor  : register(u0);

static float3 SampleClampedScaled(uint tx, uint ty)
{
    uint cx = min(tx, g_ValidWidth - 1u);
    uint cy = min(ty, g_ValidHeight - 1u);
    float2 uv = (float2(cx, cy) + 0.5f) / float2(g_ValidWidth, g_ValidHeight);
    return g_SrcTex.SampleLevel(g_Linear, uv, 0).rgb;
}

// Each thread handles 2 horizontal pixels (x = dtid.x * 2, x + 1) so FP16 stores are 4-byte aligned!
[numthreads(16, 16, 1)]
void PackRGBAToTensorCS(uint3 dtid : SV_DispatchThreadID)
{
    uint px = dtid.x;
    uint y  = dtid.y;
    uint halfW = g_TensorWidth >> 1;
    if (px >= halfW || y >= g_TensorHeight) return;

    uint x0 = px * 2u;
    uint x1 = x0 + 1u;
    float3 c0 = SampleClampedScaled(x0, y);
    float3 c1 = SampleClampedScaled(x1, y);

    uint planeElems = g_TensorWidth * g_TensorHeight;

    if (g_IsFp16 != 0u)
    {
        uint pairRowBase = y * halfW + px;
        uint planeBytes  = planeElems * 2u;

        uint rPacked = (f32tof16(c0.r) & 0xFFFFu) | ((f32tof16(c1.r) & 0xFFFFu) << 16);
        uint gPacked = (f32tof16(c0.g) & 0xFFFFu) | ((f32tof16(c1.g) & 0xFFFFu) << 16);
        uint bPacked = (f32tof16(c0.b) & 0xFFFFu) | ((f32tof16(c1.b) & 0xFFFFu) << 16);

        g_OutTensor.Store(0u * planeBytes + pairRowBase * 4u, rPacked);
        g_OutTensor.Store(1u * planeBytes + pairRowBase * 4u, gPacked);
        g_OutTensor.Store(2u * planeBytes + pairRowBase * 4u, bPacked);
    }
    else
    {
        uint base0 = (y * g_TensorWidth + x0) * 4u;
        uint base1 = base0 + 4u;
        uint planeBytes = planeElems * 4u;

        g_OutTensor.Store(0u * planeBytes + base0, asuint(c0.r));
        g_OutTensor.Store(0u * planeBytes + base1, asuint(c1.r));
        g_OutTensor.Store(1u * planeBytes + base0, asuint(c0.g));
        g_OutTensor.Store(1u * planeBytes + base1, asuint(c1.g));
        g_OutTensor.Store(2u * planeBytes + base0, asuint(c0.b));
        g_OutTensor.Store(2u * planeBytes + base1, asuint(c1.b));
    }
}

ByteAddressBuffer   g_InTensor : register(t0);
RWTexture2D<float4> g_DstTex   : register(u0);

static float3 LoadTensorPixel(uint x, uint y)
{
    uint cx = min(x, g_ValidWidth - 1u);
    uint cy = min(y, g_ValidHeight - 1u);
    uint planeElems = g_TensorWidth * g_TensorHeight;

    if (g_IsFp16 != 0u)
    {
        uint halfW = g_TensorWidth >> 1;
        uint pairIdx = cy * halfW + (cx >> 1);
        uint planeBytes = planeElems * 2u;
        uint shift = (cx & 1u) * 16u;

        uint rWord = g_InTensor.Load(0u * planeBytes + pairIdx * 4u);
        uint gWord = g_InTensor.Load(1u * planeBytes + pairIdx * 4u);
        uint bWord = g_InTensor.Load(2u * planeBytes + pairIdx * 4u);

        return saturate(float3(
            f16tof32((rWord >> shift) & 0xFFFFu),
            f16tof32((gWord >> shift) & 0xFFFFu),
            f16tof32((bWord >> shift) & 0xFFFFu)
        ));
    }
    else
    {
        uint idxBytes = (cy * g_TensorWidth + cx) * 4u;
        uint planeBytes = planeElems * 4u;
        return saturate(float3(
            asfloat(g_InTensor.Load(0u * planeBytes + idxBytes)),
            asfloat(g_InTensor.Load(1u * planeBytes + idxBytes)),
            asfloat(g_InTensor.Load(2u * planeBytes + idxBytes))
        ));
    }
}

// Unpacks [1, 3, H, W] tensor back into output RGBA8 texture (with bilinear scaling if RIFE ran at lower scale)
[numthreads(16, 16, 1)]
void UnpackTensorToRGBACS(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= g_SrcWidth || dtid.y >= g_SrcHeight) return;

    if (g_ValidWidth == g_SrcWidth && g_ValidHeight == g_SrcHeight)
    {
        float3 rgb = LoadTensorPixel(dtid.x, dtid.y);
        g_DstTex[dtid.xy] = float4(rgb, 1.0f);
        return;
    }

    // Smooth bilinear sample from valid tensor region back to source resolution
    float2 coord = (float2(dtid.xy) + 0.5f) * (float2(g_ValidWidth, g_ValidHeight) / float2(g_SrcWidth, g_SrcHeight)) - 0.5f;
    float2 baseF = floor(coord);
    float2 fracF = saturate(coord - baseF);
    int2 b = int2(baseF);

    uint x0 = uint(clamp(b.x, 0, int(g_ValidWidth) - 1));
    uint y0 = uint(clamp(b.y, 0, int(g_ValidHeight) - 1));
    uint x1 = uint(clamp(b.x + 1, 0, int(g_ValidWidth) - 1));
    uint y1 = uint(clamp(b.y + 1, 0, int(g_ValidHeight) - 1));

    float3 c00 = LoadTensorPixel(x0, y0);
    float3 c10 = LoadTensorPixel(x1, y0);
    float3 c01 = LoadTensorPixel(x0, y1);
    float3 c11 = LoadTensorPixel(x1, y1);

    float3 c0 = lerp(c00, c10, fracF.x);
    float3 c1 = lerp(c01, c11, fracF.x);
    g_DstTex[dtid.xy] = float4(lerp(c0, c1, fracF.y), 1.0f);
}

// Fast 16x9 luma grid probe for 30->60 duplicate detection & scene cut detection
// Writes 144 floats (luma in 0..255) into a small GPU buffer read back on CPU (~576 bytes)
RWStructuredBuffer<float> g_LumaGrid : register(u0);

[numthreads(16, 9, 1)]
void SampleLumaGridCS(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= 16u || dtid.y >= 9u) return;

    float sum = 0.0f;
    [unroll]
    for (uint dy = 0; dy < 2; ++dy)
    {
        [unroll]
        for (uint dx = 0; dx < 2; ++dx)
        {
            float2 uv = float2(
                (float(dtid.x * 2u + dx) + 0.5f) / 32.0f,
                (float(dtid.y * 2u + dy) + 0.5f) / 18.0f
            );
            float3 rgb = g_SrcTex.SampleLevel(g_Linear, uv, 0).rgb;
            sum += dot(rgb, float3(0.2126f, 0.7152f, 0.0722f)) * 255.0f;
        }
    }
    g_LumaGrid[dtid.y * 16u + dtid.x] = sum * 0.25f;
}
