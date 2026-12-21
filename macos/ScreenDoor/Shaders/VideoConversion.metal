#include <metal_stdlib>
using namespace metal;

struct ColorConversionUniforms {
    uint fullRange;   // 0 = Video/Limited (16-235, HDMI default), 1 = Full (0-255)
    uint packedOrder; // 0 = yuvs (Y0 Cb Y1 Cr), 1 = 2vuy (Cb Y0 Cr Y1)
    uint colorMatrix; // 0 = BT.709 (HD / HDMI default), 1 = BT.601 (SD / legacy)
    uint _pad;
};

static inline float3 ycbcrToRGB(float y, float cb, float cr, bool fullRange, uint colorMatrix) {
    float yf, cbf, crf;
    if (fullRange) {
        yf  = y;
        cbf = cb - 128.0f / 255.0f;
        crf = cr - 128.0f / 255.0f;
    } else {
        yf  = (y  - 16.0f  / 255.0f) * (255.0f / 219.0f);
        cbf = (cb - 128.0f / 255.0f) * (255.0f / 224.0f);
        crf = (cr - 128.0f / 255.0f) * (255.0f / 224.0f);
    }

    float r, g, b;
    if (colorMatrix == 1u) {
        // ITU-R BT.601
        r = yf + 1.402f * crf;
        g = yf - 0.344136f * cbf - 0.714136f * crf;
        b = yf + 1.772f * cbf;
    } else {
        // ITU-R BT.709
        r = yf + 1.5748f * crf;
        g = yf - 0.187324f * cbf - 0.468124f * crf;
        b = yf + 1.8556f * cbf;
    }
    return saturate(float3(r, g, b));
}

// MARK: - NV12 (420v / 420f) -> BGRA8Unorm (zero-copy biplanar Y + CbCr)
kernel void convertNV12ToBGRA(
    texture2d<float, access::read>   yTex       [[texture(0)]],
    texture2d<float, access::sample> cbcrTex    [[texture(1)]],
    texture2d<float, access::write>  outTex     [[texture(2)]],
    constant ColorConversionUniforms &u         [[buffer(0)]],
    uint2 gid                                   [[thread_position_in_grid]])
{
    uint w = outTex.get_width();
    uint h = outTex.get_height();
    if (gid.x >= w || gid.y >= h) return;

    constexpr sampler linearSampler(coord::normalized, address::clamp_to_edge, filter::linear);
    float y = yTex.read(gid).r;
    float2 uv = (float2(gid) + 0.5f) / float2(w, h);
    float2 cbcr = cbcrTex.sample(linearSampler, uv).rg;

    float3 rgb = ycbcrToRGB(y, cbcr.x, cbcr.y, u.fullRange != 0, u.colorMatrix);
    outTex.write(float4(rgb, 1.0f), gid);
}

// MARK: - YUY2 (yuvs / 2vuy) -> BGRA8Unorm (packed 4:2:2 wrapped as half-width rgba8Unorm)
kernel void convertYUY2ToBGRA(
    texture2d<float, access::read>  packedTex   [[texture(0)]],
    texture2d<float, access::write> outTex      [[texture(1)]],
    constant ColorConversionUniforms &u         [[buffer(0)]],
    uint2 gid                                   [[thread_position_in_grid]])
{
    uint w = outTex.get_width();
    uint h = outTex.get_height();
    if (gid.x >= w || gid.y >= h) return;

    uint pairX = gid.x >> 1;
    uint maxPairX = packedTex.get_width() - 1;
    float4 p0 = packedTex.read(uint2(min(pairX, maxPairX), gid.y));

    float y, cb, cr;
    bool isOdd = (gid.x & 1u) != 0u;
    if (u.packedOrder == 0u) {
        // yuvs: [Y0, Cb, Y1, Cr]
        y  = isOdd ? p0.b : p0.r;
        cb = p0.g;
        cr = p0.a;
        if (isOdd && pairX < maxPairX) {
            float4 p1 = packedTex.read(uint2(pairX + 1, gid.y));
            cb = 0.5f * (cb + p1.g);
            cr = 0.5f * (cr + p1.a);
        }
    } else {
        // 2vuy: [Cb, Y0, Cr, Y1]
        y  = isOdd ? p0.a : p0.g;
        cb = p0.r;
        cr = p0.b;
        if (isOdd && pairX < maxPairX) {
            float4 p1 = packedTex.read(uint2(pairX + 1, gid.y));
            cb = 0.5f * (cb + p1.r);
            cr = 0.5f * (cr + p1.b);
        }
    }

    float3 rgb = ycbcrToRGB(y, cb, cr, u.fullRange != 0, u.colorMatrix);
    outTex.write(float4(rgb, 1.0f), gid);
}

// MARK: - Frame Difference Kernel (for 30->60 duplicate detection & scene cut detection)
// Samples a 32x18 grid across the quarter-res luma textures and writes 16x9 block MADs into diffOut.
kernel void computeFrameDiff(
    texture2d<float, access::sample> currLuma [[texture(0)]],
    texture2d<float, access::sample> prevLuma [[texture(1)]],
    device float *tileDiffs                   [[buffer(0)]],
    uint2 gid                                 [[thread_position_in_grid]])
{
    // Grid: 16 x 9 = 144 tiles
    if (gid.x >= 16 || gid.y >= 9) return;
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);

    float accum = 0.0f;
    // 4x4 subsamples per tile = 2,304 total samples across frame (instantaneous on GPU)
    for (uint dy = 0; dy < 4; ++dy) {
        for (uint dx = 0; dx < 4; ++dx) {
            float2 uv = float2(
                (float(gid.x * 4 + dx) + 0.5f) / 64.0f,
                (float(gid.y * 4 + dy) + 0.5f) / 36.0f
            );
            float c = currLuma.sample(s, uv).r;
            float p = prevLuma.sample(s, uv).r;
            accum += abs(c - p);
        }
    }
    tileDiffs[gid.y * 16 + gid.x] = accum / 16.0f;
}

// MARK: - Present Fullscreen Quad with Aspect Fit & Optional Subtle Contrast-Adaptive Sharpening
struct PresentUniforms {
    float2 scale;     // Aspect-fit UV scale (x, y)
    float  sharpness; // 0.0 = off, up to 0.5 = subtle CAS sharpening
    float  _pad;
};

struct VertexOut {
    float4 position [[position]];
    float2 uv;
};

vertex VertexOut presentVertex(
    uint vid [[vertex_id]],
    constant PresentUniforms &u [[buffer(0)]])
{
    constexpr float2 positions[4] = {
        float2(-1.0f, -1.0f),
        float2( 1.0f, -1.0f),
        float2(-1.0f,  1.0f),
        float2( 1.0f,  1.0f)
    };
    constexpr float2 uvs[4] = {
        float2(0.0f, 1.0f),
        float2(1.0f, 1.0f),
        float2(0.0f, 0.0f),
        float2(1.0f, 0.0f)
    };
    VertexOut out;
    out.position = float4(positions[vid] * u.scale, 0.0f, 1.0f);
    out.uv = uvs[vid];
    return out;
}

fragment float4 presentFragment(
    VertexOut in [[stage_in]],
    texture2d<float, access::sample> colorTex [[texture(0)]],
    constant PresentUniforms &u [[buffer(0)]])
{
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    float3 c = colorTex.sample(s, in.uv).rgb;

    if (u.sharpness > 0.001f) {
        float2 texel = 1.0f / float2(colorTex.get_width(), colorTex.get_height());
        float3 n = colorTex.sample(s, in.uv + float2(0.0f, -texel.y)).rgb;
        float3 s2 = colorTex.sample(s, in.uv + float2(0.0f,  texel.y)).rgb;
        float3 w = colorTex.sample(s, in.uv + float2(-texel.x, 0.0f)).rgb;
        float3 e = colorTex.sample(s, in.uv + float2( texel.x, 0.0f)).rgb;

        float3 mn = min(c, min(min(n, s2), min(w, e)));
        float3 mx = max(c, max(max(n, s2), max(w, e)));
        float3 amp = sqrt(saturate(min(mn, 1.0f - mx) / max(mx, float3(1e-4f))));
        float3 weight = -amp * (u.sharpness * 0.2f);
        float3 sharpened = (c + (n + s2 + w + e) * weight) / (1.0f + 4.0f * weight);
        c = saturate(sharpened);
    }

    return float4(c, 1.0f);
}
