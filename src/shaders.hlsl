// The card sends YUY2: two pixels packed as (Y0, U, Y1, V). We upload it as an
// RGBA8 texture of half width and let the GPU turn it into RGB.
Texture2D<float4> srcTex : register(t0);
SamplerState linearClamp : register(s0);

cbuffer Colour : register(b0)
{
    float yOffset, yScale, cScale, srcWidth;
    float rv, gu, gv, bu;
};

struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

VSOut VSMain(uint id : SV_VertexID)
{
    VSOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

float4 PSConvert(VSOut i) : SV_Target
{
    int2 p = int2(i.pos.xy);
    int pair = p.x >> 1;
    float4 t = srcTex.Load(int3(pair, p.y, 0));
    float y = t.r;
    float2 c = t.ga;
    if (p.x & 1)
    {
        y = t.b;
        int next = min(pair + 1, (int(srcWidth) >> 1) - 1);
        c = (c + srcTex.Load(int3(next, p.y, 0)).ga) * 0.5;
    }
    y = (y - yOffset) * yScale;
    c = (c - 128.0 / 255.0) * cScale;
    return float4(saturate(float3(y + rv * c.y, y - gu * c.x - gv * c.y, y + bu * c.x)), 1);
}

float4 PSScale(VSOut i) : SV_Target
{
    return float4(srcTex.Sample(linearClamp, i.uv).rgb, 1);
}
