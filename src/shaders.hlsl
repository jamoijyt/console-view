// Capture cards send several layouts. This turns whichever one arrives into RGB on the GPU.
//   0 YUY2, 1 UYVY  two pixels packed in one RGBA texel of a half-width texture
//   2 NV12          brightness in srcTex, half-size colour in chromaTex
//   3, 4 RGB        already RGB
Texture2D<float4> srcTex : register(t0);
Texture2D<float2> chromaTex : register(t1);
SamplerState linearClamp : register(s0);

cbuffer Colour : register(b0)
{
    float yOffset, yScale, cScale, srcWidth;
    float rv, gu, gv, bu;
    int mode;
    float srcHeight;
    float2 unused;
};

struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

VSOut VSMain(uint id : SV_VertexID)
{
    VSOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

float4 LoadPair(int x, int y)     // as (Y0, U, Y1, V)
{
    float4 t = srcTex.Load(int3(x, y, 0));
    return mode == 1 ? t.grab : t;
}

float4 PSConvert(VSOut i) : SV_Target
{
    int2 p = int2(i.pos.xy);
    if (mode >= 3) return float4(srcTex.Load(int3(p, 0)).rgb, 1);

    float y;
    float2 c;
    if (mode == 2)
    {
        y = srcTex.Load(int3(p, 0)).r;
        // Colour samples line up with even pixels across, and sit between rows down.
        c = chromaTex.SampleLevel(linearClamp, float2((p.x + 1) / srcWidth, (p.y + 0.5) / srcHeight), 0);
    }
    else
    {
        int pair = p.x >> 1;
        float4 t = LoadPair(pair, p.y);
        y = t.r;
        c = t.ga;
        if (p.x & 1)
        {
            y = t.b;
            c = (c + LoadPair(min(pair + 1, (int(srcWidth) >> 1) - 1), p.y).ga) * 0.5;
        }
    }
    y = (y - yOffset) * yScale;
    c = (c - 128.0 / 255.0) * cScale;
    return float4(saturate(float3(y + rv * c.y, y - gu * c.x - gv * c.y, y + bu * c.x)), 1);
}

float4 PSScale(VSOut i) : SV_Target
{
    return float4(srcTex.Sample(linearClamp, i.uv).rgb, 1);
}
