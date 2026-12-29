// BedrockLOD Standalone Vibrant Visuals Fullscreen-Triangle Composite Shader (RTV blend onto deferredHdr)
// Works directly on Mojang's R11G11B10_FLOAT deferredHdr without requiring ALLOW_UNORDERED_ACCESS!

cbuffer LodCompositeCB : register(b0) {
    float4 g_CompParams;  // x=fadeStartBlocks, y=fadeEndBlocks, z=maxLodDistBlocks, w=fogDensity
    float4 g_FogColor;    // rgb=linear fogColor, a=nearPlane
    uint4  g_Sizes;       // x=width, y=height, z=depthInverted, w=farPlaneAsUint
};

Texture2D<float4>   g_LodColor      : register(t0);
Texture2D<float>    g_LodDepth      : register(t1);
Texture2D<float>    g_NativeDepth   : register(t2);
Texture2DMS<float>  g_NativeDepthMs : register(t2);

struct VSOut {
    float4 pos : SV_Position;
};

VSOut VSLodComposite(uint vid : SV_VertexID) {
    float2 uv = float2((vid << 1u) & 2u, vid & 2u);
    VSOut o;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float LinearizeNativeDepth(float d, float n, float f, uint invZ) {
    if (invZ != 0u) {
        if (d <= 1e-6) return 1e6;
        return (n * f) / max(n + d * (f - n), 1e-4);
    }
    if (d >= 1.0 - 1e-6) return 1e6;
    return (n * f) / max(f - d * (f - n), 1e-4);
}

float4 PSLodComposite(VSOut i) : SV_Target0 {
    int2 px = int2(i.pos.xy);
    if (px.x < 0 || px.y < 0 || px.x >= int(g_Sizes.x) || px.y >= int(g_Sizes.y)) {
        discard;
    }

    float lodDist = g_LodDepth.Load(int3(px, 0));
    if (lodDist <= 1.0) {
        discard;
    }

    float fadeStart = max(g_CompParams.x, 24.0);
    float fadeEnd   = max(g_CompParams.y, fadeStart + 8.0);
    float maxDist   = max(g_CompParams.z, fadeEnd + 64.0);
    float nearP     = max(g_FogColor.a, 0.025);
    float farP      = max(asfloat(g_Sizes.w), 128.0);

    float rawNatD   = g_NativeDepth.Load(int3(px, 0));
    float natDist   = LinearizeNativeDepth(rawNatD, nearP, farP, g_Sizes.z);
    bool  natSky    = (natDist > 5e5);

    // Strict hardware-depth handoff in standalone mode too: native chunks ALWAYS win 100%,
    // and PSLodTerrain already clips exact loaded native chunks/subchunks via g_NativeChunkMask (0 Realms void moat!).
    if (!natSky) {
        discard;
    }
    float lodWeight = smoothstep(1.5, 3.0, lodDist);
    if (lodWeight <= 0.001) {
        discard;
    }

    float3 lodHdr = max(g_LodColor.Load(int3(px, 0)).rgb, 0.0);
    float  fogT   = clamp(1.0 - exp(-max(lodDist - min(fadeStart, 96.0), 0.0) * max(g_CompParams.w, 0.0)), 0.0, 0.90);
    float  horT   = smoothstep(maxDist * 0.76, maxDist, lodDist);
    lodHdr = lerp(lodHdr, g_FogColor.rgb, saturate(max(fogT, horT)));

    return float4(lodHdr, lodWeight);
}

float4 PSLodCompositeMsaa(VSOut i) : SV_Target0 {
    int2 px = int2(i.pos.xy);
    if (px.x < 0 || px.y < 0 || px.x >= int(g_Sizes.x) || px.y >= int(g_Sizes.y)) {
        discard;
    }

    float lodDist = g_LodDepth.Load(int3(px, 0));
    if (lodDist <= 1.0) {
        discard;
    }

    float fadeStart = max(g_CompParams.x, 24.0);
    float fadeEnd   = max(g_CompParams.y, fadeStart + 8.0);
    float maxDist   = max(g_CompParams.z, fadeEnd + 64.0);
    float nearP     = max(g_FogColor.a, 0.025);
    float farP      = max(asfloat(g_Sizes.w), 128.0);

    float rawNatD   = g_NativeDepthMs.Load(px, 0);
    float natDist   = LinearizeNativeDepth(rawNatD, nearP, farP, g_Sizes.z);
    if (natDist <= 5e5) {
        discard;
    }
    float lodWeight = smoothstep(1.5, 3.0, lodDist);
    if (lodWeight <= 0.001) {
        discard;
    }

    float3 lodHdr = max(g_LodColor.Load(int3(px, 0)).rgb, 0.0);
    float  fogT   = clamp(1.0 - exp(-max(lodDist - min(fadeStart, 96.0), 0.0) * max(g_CompParams.w, 0.0)), 0.0, 0.90);
    float  horT   = smoothstep(maxDist * 0.76, maxDist, lodDist);
    lodHdr = lerp(lodHdr, g_FogColor.rgb, saturate(max(fogT, horT)));

    return float4(lodHdr, lodWeight);
}
