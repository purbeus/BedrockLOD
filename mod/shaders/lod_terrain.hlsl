#include "lod_common.hlsli"

StructuredBuffer<LodQuad> g_QuadArena     : register(t0);
Texture2D<float>          g_ShadowMap     : register(t1);
Texture2D<float>          g_HeightClipmap : register(t2);

SamplerComparisonState g_ShadowCmp : register(s0);
SamplerState           g_LinearClp : register(s1);

struct VSOut {
    float4 clipPos   : SV_Position;
    float3 worldPos  : TEXCOORD0;
    float3 normal    : TEXCOORD1;
    float3 albedo    : TEXCOORD2;
    float4 lightData : TEXCOORD3; // x=skyLight, y=blockLight, z=ao, w=flags
};

VSOut VSLodTerrain(uint vertexId : SV_VertexID) {
    uint blockStep = g_SecMeta & 0xFFu;
    uint quadBase  = g_SecMeta >> 8u;
    uint quadIdx   = quadBase + (vertexId / 6u);
    uint triVert   = vertexId % 6u;

    LodQuad q = g_QuadArena[quadIdx];
    float3 worldPos, nrm, alb;
    float skyL, blkL, ao;
    uint flags;
    UnpackLodQuadVertex(q, triVert, g_SecOriginBlocks, blockStep, worldPos, nrm, alb, skyL, blkL, flags, ao);

    VSOut o;
    float3 relPos = worldPos - g_CamPos.xyz;
    o.clipPos   = mul(float4(relPos, 1.0), g_ViewProj);
    // Reverse-Z depth nudge for quadtree parent fallback tiles (g_SecOriginBlocks.y != 0):
    // slightly smaller Z = slightly further, so hardware Early-Z cleanly rejects parent pixels
    // beneath already-drawn finer DL0..DL3 children without z-fighting or valley poke-through.
    if (g_SecOriginBlocks.y != 0) {
        o.clipPos.z *= 0.996;
    }
    o.worldPos  = worldPos;
    o.normal    = nrm;
    o.albedo    = alb;
    o.lightData = float4(skyL, blkL, ao, float(flags));
    return o;
}

struct PSOut {
    float4 color       : SV_Target0;
    float  linearDepth : SV_Target1;
};

// Tier-1: 4-tap rotated PCF on texel-snapped orthographic sun shadow map
float SampleTier1Shadow(float3 worldPos, float3 N, float3 L) {
    float ndotl = max(dot(N, L), 0.0);
    float3 biasedRel = (worldPos + N * (0.35 + 1.15 * (1.0 - ndotl))) - g_CamPos.xyz;
    float4 sc = mul(float4(biasedRel, 1.0), g_SunViewProj);
    float2 uv = float2(sc.x * 0.5 + 0.5, 0.5 - sc.y * 0.5);
    float  z  = sc.z;
    if (uv.x <= 0.002 || uv.x >= 0.998 || uv.y <= 0.002 || uv.y >= 0.998 || z <= 0.0 || z >= 1.0) {
        return 1.0;
    }

    float bias = 0.00045 + 0.0014 * (1.0 - ndotl);
    float cmpZ = saturate(z - bias);
    float tex  = g_ShadowParams.y;

    static const float2 kOffsets[4] = {
        float2(-0.70, -0.35), float2( 0.70,  0.35),
        float2(-0.35,  0.70), float2( 0.35, -0.70)
    };
    float sum = 0.0;
    [unroll] for (uint i = 0u; i < 4u; ++i) {
        sum += g_ShadowMap.SampleCmpLevelZero(g_ShadowCmp, uv + kOffsets[i] * tex, cmpZ);
    }
    return sum * 0.25;
}

// Tier-2: Horizon-wide 4-step heightfield raymarch against camera-centered 512x512 R16_UNORM clipmap
float SampleTier2HeightfieldShadow(float3 worldPos, float3 L) {
    float clipSize = max(g_ClipmapParams.x, 64.0);
    float2 sunXZ   = L.xz;
    float  xzLen   = length(sunXZ);
    if (xzLen < 1e-3 || L.y <= 0.04) return 0.35;
    float2 stepDir = sunXZ / xzLen;

    static const float kDists[4] = { 18.0, 48.0, 112.0, 220.0 };
    float vis = 1.0;
    [unroll] for (uint i = 0u; i < 4u; ++i) {
        float  d = kDists[i];
        float2 sampleXZ = worldPos.xz + stepDir * d;
        float2 uv = (sampleXZ - g_ShadowParams.zw) / clipSize;
        if (uv.x > 0.01 && uv.x < 0.99 && uv.y > 0.01 && uv.y < 0.99) {
            float mapH = g_HeightClipmap.SampleLevel(g_LinearClp, uv, 0) * 1023.0 - 64.0;
            float rayH = worldPos.y + d * (L.y / xzLen) + 2.5;
            if (mapH > rayH) {
                float pen = saturate((mapH - rayH) * 0.14);
                vis = min(vis, 1.0 - pen * 0.85);
            }
        }
    }
    return vis;
}

PSOut PSLodTerrain(VSOut i) {
    PSOut o;
    float3 relPos = i.worldPos - g_CamPos.xyz;
    float  dist   = length(relPos);
    o.linearDepth = dist;

    float3 N = normalize(i.normal);
    float3 V = -relPos * rcp(max(dist, 1e-4));
    float3 L = normalize(g_SunDir.xyz);
    uint   dimId = g_FlagsAndDim.y;
    uint   flags = uint(round(i.lightData.w));
    bool   isWater    = (flags & SPAN_FLAG_WATER) != 0u;
    bool   isEmissive = (flags & SPAN_FLAG_EMISSIVE) != 0u;

    // Classic Minecraft directional face shading + macro-AO + skylight valley darkening
    float faceShade = (N.y > 0.5) ? 1.00 : ((N.y < -0.5) ? 0.52 : ((abs(N.x) > 0.5) ? 0.86 : 0.78));
    float skyL  = i.lightData.x;
    float blkL  = i.lightData.y;
    float ao    = lerp(0.58, 1.00, i.lightData.z);
    float ndotl = max(dot(N, L), 0.0);

    float shadowVis = 1.0;
    if ((g_FlagsAndDim.x & LOD_FLAG_DISTANT_SHADOWS) != 0u) {
        if (dimId == 0u) {
            float rShad = max(g_ShadowParams.x, 128.0);
            float t1 = (dist < rShad) ? SampleTier1Shadow(i.worldPos, N, L) : 1.0;
            float t2 = SampleTier2HeightfieldShadow(i.worldPos, L);
            float blendT2 = smoothstep(rShad * 0.75, rShad * 0.98, dist);
            float rawVis  = lerp(min(t1, lerp(1.0, t2, 0.45)), t2, blendT2);
            shadowVis     = lerp(1.0, rawVis, g_SunRadiance.w);
        } else if (dimId == 2u) {
            // End floating islands: crisp underside & heightfield occlusion
            shadowVis = lerp(1.0, SampleTier2HeightfieldShadow(i.worldPos, normalize(float3(0.45, 0.75, 0.48))), 0.65);
        } else {
            // Nether: ambient cavern occlusion
            shadowVis = lerp(0.55, 1.0, ao);
        }
    }

    // Match VibrantPT linear HDR radiance (0.31x ~ 1/pi) or standalone Vibrant Visuals pre-exposure (~0.25x tunable)
    const bool  isInterop = (g_FlagsAndDim.x & LOD_FLAG_VIBRANTPT_SCALE) != 0u;
    const float scale     = (g_CamPos.w > 0.001) ? g_CamPos.w : (isInterop ? 0.31 : 0.25);
    const float rain      = saturate(g_SkyZenith.w);

    float3 outRgb = float3(0.0, 0.0, 0.0);
    if (dimId == 0u) {
        // Overworld: exact rain/overcast sun attenuation + sky ambient matching VibrantPT
        float3 sunRad   = max(g_SunRadiance.rgb, float3(0.02, 0.02, 0.03)) * (1.0 - 0.72 * rain);
        float3 skyBase  = lerp(g_SkyHorizon.rgb, g_SkyZenith.rgb, 0.45);
        float  skyLuma  = dot(skyBase, float3(0.2126, 0.7152, 0.0722));
        float3 overcast = lerp(skyBase, float3(skyLuma * 0.90, skyLuma * 0.95, skyLuma * 1.04), 0.55 * rain) * (1.0 - 0.32 * rain);
        float3 skyAmb   = overcast * (0.28 + 0.72 * skyL);
        float3 direct   = i.albedo * sunRad * (ndotl * shadowVis * 0.95);
        float3 ambient  = i.albedo * skyAmb * (faceShade * ao * 0.58);
        outRgb = (direct + ambient) * scale;

        if (isWater) {
            // Physically balanced Schlick Fresnel sky reflection in true linear HDR radiance space
            // (do NOT divide sky radiance by pi/0.31 in VibrantPT interop — matches native sky-reflecting water!)
            float3 R       = reflect(-V, N);
            float3 H       = normalize(L + V);
            float  fresnel = 0.04 + 0.96 * pow(1.0 - saturate(dot(N, V)), 4.0);
            float  spec    = pow(max(dot(N, H), 0.0), 64.0) * shadowVis * (1.0 - 0.78 * rain);
            float3 skyRefl = lerp(g_SkyHorizon.rgb, g_SkyZenith.rgb, saturate(R.y * 0.65 + 0.15));
            float  rLuma   = dot(skyRefl, float3(0.2126, 0.7152, 0.0722));
            skyRefl        = lerp(skyRefl, float3(rLuma * 0.92, rLuma * 0.97, rLuma * 1.06), 0.55 * rain) * (1.0 - 0.38 * rain);
            float  reflExp = isInterop ? 0.88 : scale;
            outRgb = lerp(outRgb, skyRefl * reflExp, fresnel * 0.85) + sunRad * (spec * 0.40 * scale);
        }
    } else if (dimId == 1u) {
        // Nether warm cavern bounce + directional rock relief
        float3 netherAmb = float3(0.28, 0.10, 0.08) * (0.55 + 0.45 * faceShade) * ao;
        outRgb = (i.albedo * netherAmb) * scale;
    } else {
        // End pale violet skylight + crisp island silhouettes
        float3 endAmb = float3(0.22, 0.19, 0.28) * (0.50 + 0.50 * faceShade) * ao * shadowVis;
        outRgb = (i.albedo * endAmb) * scale;
    }

    if (isEmissive || blkL > 0.05) {
        outRgb += (i.albedo * (isEmissive ? 1.85 : (blkL * 0.55))) * scale;
    }

    o.color = float4(max(outRgb, 0.0), 1.0);
    return o;
}
