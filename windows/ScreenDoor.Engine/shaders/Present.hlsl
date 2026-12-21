// Aspect-fit fullscreen presentation shader with optional subtle CAS sharpening.

cbuffer PresentCB : register(b0)
{
    float2 g_Scale;     // Aspect-fit NDC scale (x, y)
    float  g_Sharpness; // 0.0 .. 0.5 (used when upscaling is Off; FSR mode uses RCAS)
    float  _pad;
    float2 g_TexelSize; // 1.0 / sourceTexDims
    float2 _pad2;
};

struct VSOut
{
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut PresentVS(uint vid : SV_VertexID)
{
    static const float2 positions[4] = {
        float2(-1.0f, -1.0f),
        float2( 1.0f, -1.0f),
        float2(-1.0f,  1.0f),
        float2( 1.0f,  1.0f)
    };
    static const float2 uvs[4] = {
        float2(0.0f, 1.0f),
        float2(1.0f, 1.0f),
        float2(0.0f, 0.0f),
        float2(1.0f, 0.0f)
    };

    VSOut o;
    o.pos = float4(positions[vid] * g_Scale, 0.0f, 1.0f);
    o.uv  = uvs[vid];
    return o;
}

Texture2D<float4> g_ColorTex : register(t0);
SamplerState      g_Linear   : register(s0);

float4 PresentPS(VSOut i) : SV_TARGET
{
    float3 c = g_ColorTex.SampleLevel(g_Linear, i.uv, 0).rgb;

    if (g_Sharpness > 0.001f)
    {
        float3 n  = g_ColorTex.SampleLevel(g_Linear, i.uv + float2(0.0f, -g_TexelSize.y), 0).rgb;
        float3 s2 = g_ColorTex.SampleLevel(g_Linear, i.uv + float2(0.0f,  g_TexelSize.y), 0).rgb;
        float3 w  = g_ColorTex.SampleLevel(g_Linear, i.uv + float2(-g_TexelSize.x, 0.0f), 0).rgb;
        float3 e  = g_ColorTex.SampleLevel(g_Linear, i.uv + float2( g_TexelSize.x, 0.0f), 0).rgb;

        float3 mn = min(c, min(min(n, s2), min(w, e)));
        float3 mx = max(c, max(max(n, s2), max(w, e)));
        float3 amp = sqrt(saturate(min(mn, 1.0f - mx) / max(mx, float3(1e-4f, 1e-4f, 1e-4f))));
        float3 weight = -amp * (g_Sharpness * 0.25f);
        float3 sharpened = (c + (n + s2 + w + e) * weight) / (1.0f + 4.0f * weight);
        c = saturate(sharpened);
    }

    return float4(c, 1.0f);
}
