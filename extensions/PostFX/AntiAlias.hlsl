#include "PostFX.hlsl"

// Single-mip resources, with clamp samplers supplied by the D3D12 root signature.
SamplerState LinearClamp : register(s0);
SamplerState PointClamp : register(s1);
Texture2D Aux : register(t1);
Texture2D Search : register(t2);

#define SMAA_PRESET_MEDIUM
#define SMAA_RT_METRICS float4(InvSize, rcp(InvSize))
#define SMAA_CUSTOM_SL
#define SMAATexture2D(tex) Texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(LinearClamp, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(PointClamp, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearClamp, coord, 0, offset)
#define SMAASample SMAASampleLevelZero
#define SMAASamplePoint SMAASampleLevelZeroPoint
#define SMAASampleOffset SMAASampleLevelZeroOffset
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
#include "../../external/SMAA/SMAA.hlsl"

float2 Edges(VSOut i) : SV_Target
{
    float4 offsets[3];
    SMAAEdgeDetectionVS(i.uv, offsets);
    return SMAALumaEdgeDetectionPS(i.uv, offsets, Scene);
}

float4 Weights(VSOut i) : SV_Target
{
    float2 pixel;
    float4 offsets[3];
    SMAABlendingWeightCalculationVS(i.uv, pixel, offsets);
    // The second pass binds the edge map, area table and search table at t0..t2.
    return SMAABlendingWeightCalculationPS(i.uv, pixel, offsets, Scene, Aux, Search, 0);
}

float4 Resolve(VSOut i) : SV_Target
{
    float4 offset;
    SMAANeighborhoodBlendingVS(i.uv, offset);
    float3 aa = SMAANeighborhoodBlendingPS(i.uv, offset, Scene, Aux).rgb;
    int2 p = int2(i.pos.xy);
    float3 c = Scene.Load(int3(p, 0)).rgb;
    // Keep the original detail away from edges. Avoid sharpening the steps we just removed.
    float keep = saturate(1.0 - 32.0 * Luma(abs(aa - c)));
    return Grade(i, saturate(aa + keep * (SharpenScene(p, c) - c)));
}
