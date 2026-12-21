#include <metal_stdlib>
using namespace metal;

// MARK: - Luma Extraction & Pyramid Construction

// Downsamples full-res BGRA (e.g. 1920x1080) to quarter-res luma (480x270) with 4x4 box average
kernel void buildQuarterLuma(
    texture2d<float, access::sample> colorTex [[texture(0)]],
    texture2d<float, access::write>  lumaOut  [[texture(1)]],
    uint2 gid                                 [[thread_position_in_grid]])
{
    uint outW = lumaOut.get_width();
    uint outH = lumaOut.get_height();
    if (gid.x >= outW || gid.y >= outH) return;

    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 invSize = 1.0f / float2(outW, outH);
    float2 baseUV = (float2(gid) + 0.5f) * invSize;
    float2 off = 0.25f * invSize;

    // 4 bilinear taps cover the full 4x4 source block cleanly (16 pixels averaged!)
    float3 c0 = colorTex.sample(s, baseUV + float2(-off.x, -off.y)).rgb;
    float3 c1 = colorTex.sample(s, baseUV + float2( off.x, -off.y)).rgb;
    float3 c2 = colorTex.sample(s, baseUV + float2(-off.x,  off.y)).rgb;
    float3 c3 = colorTex.sample(s, baseUV + float2( off.x,  off.y)).rgb;
    float3 avg = 0.25f * (c0 + c1 + c2 + c3);
    float luma = dot(avg, float3(0.2126f, 0.7152f, 0.0722f));
    lumaOut.write(float4(luma, 0.0f, 0.0f, 1.0f), gid);
}

// 2x Gaussian-like pyramid downsample between luma levels
kernel void downsampleLuma2x(
    texture2d<float, access::sample> srcLuma [[texture(0)]],
    texture2d<float, access::write>  dstLuma [[texture(1)]],
    uint2 gid                                [[thread_position_in_grid]])
{
    uint outW = dstLuma.get_width();
    uint outH = dstLuma.get_height();
    if (gid.x >= outW || gid.y >= outH) return;

    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 invSrc = 1.0f / float2(srcLuma.get_width(), srcLuma.get_height());
    float2 uv = (float2(gid) + 0.5f) / float2(outW, outH);

    // 5-tap tent/Gaussian approximation
    float c  = srcLuma.sample(s, uv).r * 0.4f;
    float n  = srcLuma.sample(s, uv + float2(0.0f, -invSrc.y)).r * 0.15f;
    float s2 = srcLuma.sample(s, uv + float2(0.0f,  invSrc.y)).r * 0.15f;
    float w  = srcLuma.sample(s, uv + float2(-invSrc.x, 0.0f)).r * 0.15f;
    float e  = srcLuma.sample(s, uv + float2( invSrc.x, 0.0f)).r * 0.15f;
    dstLuma.write(float4(c + n + s2 + w + e, 0.0f, 0.0f, 1.0f), gid);
}

// MARK: - Coarse Block-Match Initialization at Coarsest Pyramid Level (60x34)
// Computes flow vector v = prevPos - currPos (in coarsest-level pixels) so prev(p + v) ~= curr(p).
kernel void opticalFlowCoarseInit(
    texture2d<float, access::sample> currLuma [[texture(0)]],
    texture2d<float, access::sample> prevLuma [[texture(1)]],
    texture2d<float, access::write>  flowOut  [[texture(2)]],
    uint2 gid                                 [[thread_position_in_grid]])
{
    uint w = flowOut.get_width();
    uint h = flowOut.get_height();
    if (gid.x >= w || gid.y >= h) return;

    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 inv = 1.0f / float2(w, h);
    float2 p = float2(gid) + 0.5f;

    // Sample 3x3 patch around curr(p)
    float patch[9];
    int idx = 0;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            patch[idx++] = currLuma.sample(s, (p + float2(dx, dy)) * inv).r;
        }
    }

    // Zero-motion cost first (slight bias toward zero to keep static HUDs rock-solid)
    float bestCost = 0.0f;
    idx = 0;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            float pv = prevLuma.sample(s, (p + float2(dx, dy)) * inv).r;
            bestCost += abs(pv - patch[idx++]);
        }
    }
    float zeroBias = 0.015f; // tiny threshold against sensor/capture noise
    float2 bestFlow = float2(0.0f);

    // Search radius +/- 3 at 60x34 = +/- 96 pixels at 1080p!
    for (int sy = -3; sy <= 3; ++sy) {
        for (int sx = -3; sx <= 3; ++sx) {
            if (sx == 0 && sy == 0) continue;
            float cost = zeroBias + 0.0015f * length(float2(sx, sy));
            idx = 0;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    float pv = prevLuma.sample(s, (p + float2(sx + dx, sy + dy)) * inv).r;
                    cost += abs(pv - patch[idx++]);
                }
            }
            if (cost < bestCost) {
                bestCost = cost;
                bestFlow = float2(sx, sy);
            }
        }
    }

    flowOut.write(float4(bestFlow, 0.0f, 1.0f), gid);
}

// MARK: - Iterative Gauss-Newton Lucas-Kanade Optical Flow Refinement
// Refines flow = prevPos - currPos using 5x5 Gaussian-weighted window around each pixel.
struct FlowRefineUniforms {
    uint hasCoarseInput; // 0 = refine flowIn at same res, 1 = upsample flowIn (x2)
    uint iterations;
    float maxMagnitude;  // clamp max flow in current level pixels
    float regularization;
};

kernel void opticalFlowRefineLK(
    texture2d<float, access::sample> currLuma [[texture(0)]],
    texture2d<float, access::sample> prevLuma [[texture(1)]],
    texture2d<float, access::sample> flowIn   [[texture(2)]],
    texture2d<float, access::write>  flowOut  [[texture(3)]],
    constant FlowRefineUniforms &u            [[buffer(0)]],
    uint2 gid                                 [[thread_position_in_grid]])
{
    uint w = flowOut.get_width();
    uint h = flowOut.get_height();
    if (gid.x >= w || gid.y >= h) return;

    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 inv = 1.0f / float2(w, h);
    float2 p = float2(gid) + 0.5f;

    float2 flow = flowIn.sample(s, p * inv).xy;
    if (u.hasCoarseInput != 0u) {
        flow *= 2.0f;
    }

    // 5-tap separable Gaussian weights: [1, 4, 6, 4, 1] / 16
    constexpr float gw[5] = { 0.0625f, 0.25f, 0.375f, 0.25f, 0.0625f };

    for (uint iter = 0; iter < u.iterations; ++iter) {
        float sxx = 0.0f, syy = 0.0f, sxy = 0.0f;
        float bx  = 0.0f, by  = 0.0f;

        for (int dy = -2; dy <= 2; ++dy) {
            float wy = gw[dy + 2];
            for (int dx = -2; dx <= 2; ++dx) {
                float weight = wy * gw[dx + 2];
                float2 q = p + float2(dx, dy);
                float2 qWarped = q + flow;

                float cVal = currLuma.sample(s, q * inv).r;
                float pVal = prevLuma.sample(s, qWarped * inv).r;

                // Spatial gradient of prevLuma at warped location
                float pR = prevLuma.sample(s, (qWarped + float2( 1.0f, 0.0f)) * inv).r;
                float pL = prevLuma.sample(s, (qWarped + float2(-1.0f, 0.0f)) * inv).r;
                float pD = prevLuma.sample(s, (qWarped + float2( 0.0f, 1.0f)) * inv).r;
                float pU = prevLuma.sample(s, (qWarped + float2( 0.0f,-1.0f)) * inv).r;

                float ix = 0.5f * (pR - pL);
                float iy = 0.5f * (pD - pU);
                // Linearized brightness constancy: prev(q + flow + d) = curr(q)
                // => ix * dx + iy * dy = curr(q) - prev(q + flow)
                float rhs = cVal - pVal;

                sxx += weight * ix * ix;
                syy += weight * iy * iy;
                sxy += weight * ix * iy;
                bx  += weight * ix * rhs;
                by  += weight * iy * rhs;
            }
        }

        float lam = u.regularization;
        float a = sxx + lam;
        float d = syy + lam;
        float det = a * d - sxy * sxy;
        if (det > 1e-7f) {
            float invDet = 1.0f / det;
            float2 delta = float2(d * bx - sxy * by, -sxy * bx + a * by) * invDet;
            // Clamp single-iteration step for stability
            float stepLen = length(delta);
            if (stepLen > 2.5f) {
                delta *= (2.5f / stepLen);
            }
            flow += delta;
        }
    }

    // Clamp total motion vector magnitude
    float mag = length(flow);
    if (mag > u.maxMagnitude) {
        flow *= (u.maxMagnitude / mag);
    }

    // Photometric consistency check: if warped patch error is worse than zero-motion,
    // attenuate flow so static HUD/UI overlays never tear or wobble.
    float errWarped = 0.0f;
    float errZero   = 0.0f;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            float2 q = p + float2(dx, dy);
            float cVal = currLuma.sample(s, q * inv).r;
            errWarped += abs(prevLuma.sample(s, (q + flow) * inv).r - cVal);
            errZero   += abs(prevLuma.sample(s, q * inv).r - cVal);
        }
    }
    if (errWarped > errZero + 0.02f) {
        flow *= 0.25f;
    } else if (errZero < 0.015f) {
        // Completely static region (HUD / static background)
        flow = float2(0.0f);
    }

    flowOut.write(float4(flow, 0.0f, 1.0f), gid);
}

// MARK: - Edge-Aware Bilateral Flow Smoothing
// Smooths flow while respecting luma boundaries so moving characters don't bleed into background.
kernel void opticalFlowBilateralSmooth(
    texture2d<float, access::read> flowIn   [[texture(0)]],
    texture2d<float, access::read> currLuma [[texture(1)]],
    texture2d<float, access::write> flowOut [[texture(2)]],
    uint2 gid                               [[thread_position_in_grid]])
{
    uint w = flowOut.get_width();
    uint h = flowOut.get_height();
    if (gid.x >= w || gid.y >= h) return;

    float centerLuma = currLuma.read(gid).r;
    float2 centerFlow = flowIn.read(gid).xy;

    float2 accumFlow = float2(0.0f);
    float accumW = 0.0f;

    constexpr float spatialW[3] = { 1.0f, 0.65f, 0.3f };

    for (int dy = -2; dy <= 2; ++dy) {
        int ny = clamp(int(gid.y) + dy, 0, int(h) - 1);
        for (int dx = -2; dx <= 2; ++dx) {
            int nx = clamp(int(gid.x) + dx, 0, int(w) - 1);
            uint2 np = uint2(nx, ny);
            float nLuma = currLuma.read(np).r;
            float2 nFlow = flowIn.read(np).xy;

            float dLuma = nLuma - centerLuma;
            float rangeW = exp(-(dLuma * dLuma) * 180.0f); // edge-stopping at ~7% luma edge
            float distIdx = min(abs(dx) + abs(dy), 2);
            float sw = spatialW[int(distIdx)];

            // Outlier rejection against wild neighbor vectors
            float dFlow = length(nFlow - centerFlow);
            float flowW = exp(-dFlow * 0.25f);

            float weight = sw * rangeW * flowW;
            accumFlow += nFlow * weight;
            accumW += weight;
        }
    }

    float2 smoothed = (accumW > 1e-5f) ? (accumFlow / accumW) : centerFlow;
    flowOut.write(float4(smoothed, 0.0f, 1.0f), gid);
}
