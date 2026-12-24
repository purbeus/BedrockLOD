// BedrockLOD Standalone Vibrant Visuals Composite Compute Shader (CMD[70] deferredHdr splice)
// Used ONLY when VibrantPT is absent.

cbuffer LodCompositeCB : register(b0) {
    float4 g_CompParams;  // x=fadeStartBlocks, y=fadeEndBlocks, z=maxLodDistBlocks, w=fogDensity
    float4 g_FogColor;    // rgb=linear fogColor, a=nearPlane
    uint4  g_Sizes;       // x=width, y=height, z=depthInverted, w=farPlaneAsUint
};

Texture2D<float4>   g_LodColor    : register(t0);
Texture2D<float>    g_LodDepth    : register(t1);
Texture2D<float>    g_NativeDepth : register(t2);
RWTexture2D<float4> g_DeferredHdr : register(u0);

float LinearizeNativeDepth(float d, float n, float f, uint invZ) {
    if (invZ != 0u) {
        if (d <= 1e-6) return 1e6;
        return (n * f) / max(n + d * (f - n), 1e-4);
    }
    if (d >= 1.0 - 1e-6) return 1e6;
    return (n * f) / max(f - d * (f - n), 1e-4);
}

[numthreads(8, 8, 1)]
void CSLodComposite(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_Sizes.x || tid.y >= g_Sizes.y) return;
    int2 px = int2(tid.xy);

    float lodDist = g_LodDepth.Load(int3(px, 0));
    if (lodDist <= 1.0) return;

    float fadeStart = max(g_CompParams.x, 24.0);
    float fadeEnd   = max(g_CompParams.y, fadeStart + 8.0);
    float maxDist   = max(g_CompParams.z, fadeEnd + 64.0);
    float nearP     = max(g_FogColor.a, 0.025);
    float farP      = max(asfloat(g_Sizes.w), 128.0);

    float rawNatD   = g_NativeDepth.Load(int3(px, 0));
    float natDist   = LinearizeNativeDepth(rawNatD, nearP, farP, g_Sizes.z);
    bool  natSky    = (natDist > 5e5);

    float lodWeight = 0.0;
    if (natSky) {
        lodWeight = smoothstep(fadeStart * 0.65, fadeStart, lodDist);
    } else if (natDist >= fadeStart && lodDist >= fadeStart * 0.75) {
        float ign   = frac(52.9829189 * frac(dot(float2(px), float2(0.06711056, 0.00583715))));
        float bandT = saturate((natDist - fadeStart) * rcp(max(fadeEnd - fadeStart, 1.0)));
        lodWeight   = smoothstep(0.0, 1.0, saturate(bandT + (ign - 0.5) * 0.35));
    }

    if (lodWeight <= 0.001) return;

    float4 dstHdr = g_DeferredHdr[px];
    float3 lodHdr = max(g_LodColor.Load(int3(px, 0)).rgb, 0.0);
    float  fogT   = 1.0 - exp(-max(lodDist - fadeStart, 0.0) * max(g_CompParams.w, 0.0001));
    float  horT   = smoothstep(maxDist * 0.72, maxDist, lodDist);
    lodHdr = lerp(lodHdr, g_FogColor.rgb, saturate(max(fogT * 0.80, horT)));

    g_DeferredHdr[px] = float4(lerp(dstHdr.rgb, lodHdr, lodWeight), dstHdr.a);
}
