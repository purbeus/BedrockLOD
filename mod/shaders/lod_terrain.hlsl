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

    // Instant 0.00ms F9 "Hide Nether Ceiling" toggle: degenerate ceiling quads (word1 bit 31) with zero remeshing!
    if (((g_FlagsAndDim.x & LOD_FLAG_HIDE_NETHER_CEILING) != 0u) && (((q.word1 >> 31u) & 1u) != 0u)) {
        VSOut deg;
        deg.clipPos   = float4(0.0, 0.0, 0.0, 0.0);
        deg.worldPos  = float3(0.0, 0.0, 0.0);
        deg.normal    = float3(0.0, 1.0, 0.0);
        deg.albedo    = float3(0.0, 0.0, 0.0);
        deg.lightData = float4(0.0, 0.0, 0.0, 0.0);
        return deg;
    }

    // 4-bit quadrant-culled parent fallback (bits 0..3 of g_SecOriginBlocks.y):
    // Degenerate any quad whose quadrant is already covered by a resident finer child (zero slab overlap/z-fighting!)
    uint secFlags    = uint(g_SecOriginBlocks.y);
    uint coveredMask = secFlags & 0xFu;
    if (coveredMask != 0u) {
        uint qx   = ((q.word0 & 63u) >= 32u) ? 1u : 0u;
        uint qz   = (((q.word0 >> 6u) & 63u) >= 32u) ? 1u : 0u;
        uint qBit = 1u << ((qz << 1u) | qx);
        if ((coveredMask & qBit) != 0u) {
            VSOut deg;
            deg.clipPos   = float4(0.0, 0.0, 0.0, 0.0);
            deg.worldPos  = float3(0.0, 0.0, 0.0);
            deg.normal    = float3(0.0, 1.0, 0.0);
            deg.albedo    = float3(0.0, 0.0, 0.0);
            deg.lightData = float4(0.0, 0.0, 0.0, 0.0);
            return deg;
        }
    }

    float3 worldPos, nrm, alb;
    float skyL, blkL, ao;
    uint flags;
    UnpackLodQuadVertex(q, triVert, g_SecOriginBlocks, blockStep, worldPos, nrm, alb, skyL, blkL, flags, ao);

    VSOut o;
    float3 relPos = worldPos - g_CamPos.xyz;
    o.clipPos   = mul(float4(relPos, 1.0), g_ViewProj);
    // Reverse-Z depth nudge for quadtree parent fallback tiles (bit 4 of g_SecOriginBlocks.y)
    if ((secFlags & 0x10u) != 0u) {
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
    float  sunLen = length(g_SunDir.xyz);
    float3 L = (sunLen > 1e-4) ? (g_SunDir.xyz * rcp(sunLen)) : float3(0.35, 0.85, 0.38);
    uint   dimId      = g_FlagsAndDim.y;
    uint   flags      = uint(round(i.lightData.w));
    bool   isWater    = (flags & SPAN_FLAG_WATER) != 0u;
    bool   isEmissive = (flags & SPAN_FLAG_EMISSIVE) != 0u;
    bool   isCoolEmit = (flags & SPAN_FLAG_COOL_LIGHT) != 0u;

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

    // Match VibrantPT linear HDR radiance (~0.37x in interop) or standalone Vibrant Visuals pre-exposure (~0.25x tunable)
    // CRITICAL: Use g_SunDir.w (signed sunElevationSin, -1..+1), NOT g_SunDir.y! At night VibrantPT sets g_SunDir.xyz
    // to the MOON direction (positive Y > 0), so g_SunDir.y stayed positive and kept dayFactor=1.0 all night!
    const bool  isInterop   = (g_FlagsAndDim.x & LOD_FLAG_VIBRANTPT_SCALE) != 0u;
    const float scale       = (g_CamPos.w > 0.001) ? g_CamPos.w : (isInterop ? 0.37 : 0.25);
    const float rain        = saturate(g_SkyZenith.w);
    const float sunEl       = g_SunDir.w;
    const float dayFactor   = smoothstep(-0.08, 0.18, sunEl);
    const float nightFactor = 1.0 - dayFactor;

    float3 outRgb = float3(0.0, 0.0, 0.0);
    if (dimId == 0u) {
        // Overworld: true signed-elevation day->night darkening so night sand/beaches & water match pitch-dark native terrain
        float3 sunRad     = max(g_SunRadiance.rgb, float3(0.0, 0.0, 0.0)) * (1.0 - 0.72 * rain);
        float3 skyBase    = max(lerp(g_SkyHorizon.rgb, g_SkyZenith.rgb, 0.42), float3(0.0, 0.0, 0.0));
        float  skyLuma    = dot(skyBase, float3(0.2126, 0.7152, 0.0722));
        float3 overcast   = lerp(skyBase, float3(skyLuma * 0.90, skyLuma * 0.95, skyLuma * 1.04), 0.55 * rain) * (1.0 - 0.32 * rain);
        float3 nightSkyC  = float3(0.006, 0.011, 0.020) * (1.0 - 0.35 * rain);
        float3 effSkyBase = lerp(min(overcast, nightSkyC * 2.2), overcast, dayFactor);
        float3 warmBounce = float3(1.06, 1.02, 0.92) * (0.14 * dayFactor * (1.0 - 0.75 * rain));
        float3 skyAmb     = effSkyBase * (0.28 + 0.72 * skyL) + sunRad * warmBounce;

        // At night (sunEl < 0), g_SunDir.xyz is already the unit moon direction; during twilight/day use opposite of sun
        float3 moonDir    = (sunEl < 0.0 && L.y > 0.05) ? L : normalize(float3(-L.x, max(-L.y, 0.18), -L.z));
        float  moonNdotL  = max(dot(N, moonDir), 0.0);
        float3 directSun  = i.albedo * sunRad * (ndotl * shadowVis * 1.12 * dayFactor);
        float3 directMoon = i.albedo * float3(0.008, 0.013, 0.022) * (moonNdotL * (0.35 + 0.65 * skyL) * nightFactor * (1.0 - 0.65 * rain));
        float  ambGain    = lerp(0.14, 0.64, dayFactor);
        float3 ambient    = i.albedo * skyAmb * (faceShade * ao * ambGain);
        outRgb = (directSun + directMoon + ambient) * scale;

        if (isWater) {
            // Day turquoise (0.06,0.24,0.30) -> midnight pitch-dark navy (0.0012,0.0025,0.0050), Fresnel scaled by live sky
            float3 R        = reflect(-V, N);
            float3 hvRaw    = L + V;
            float  hvLen    = length(hvRaw);
            float3 H        = (hvLen > 1e-4) ? (hvRaw * rcp(hvLen)) : N;
            float3 hmRaw    = moonDir + V;
            float  hmLen    = length(hmRaw);
            float3 Hmoon    = (hmLen > 1e-4) ? (hmRaw * rcp(hmLen)) : N;
            float  fresnel  = 0.05 + 0.95 * pow(1.0 - saturate(dot(N, V)), 4.0);
            float  sunSpec  = pow(max(dot(N, H), 0.0), 64.0) * shadowVis * (1.0 - 0.78 * rain) * dayFactor;
            float  moonSpec = pow(max(dot(N, Hmoon), 0.0), 48.0) * (1.0 - 0.78 * rain) * nightFactor;

            float3 dayBody   = float3(0.06, 0.24, 0.30) * (1.0 - 0.35 * rain) * (0.65 + 0.35 * shadowVis);
            float3 nightBody = float3(0.0012, 0.0025, 0.0050) * (1.0 - 0.30 * rain);
            float3 waterBody = lerp(nightBody, dayBody, dayFactor);
            float3 waterBase = lerp(outRgb, waterBody, isInterop ? 0.78 : 0.48);

            float3 skyRefl = max(lerp(g_SkyHorizon.rgb, g_SkyZenith.rgb, saturate(R.y * 0.65 + 0.15)), float3(0.0, 0.0, 0.0));
            float  rLuma   = dot(skyRefl, float3(0.2126, 0.7152, 0.0722));
            skyRefl        = lerp(skyRefl, float3(rLuma * 0.92, rLuma * 0.97, rLuma * 1.06), 0.55 * rain) * (1.0 - 0.38 * rain);
            skyRefl        = lerp(min(skyRefl, float3(0.012, 0.022, 0.036)), skyRefl, dayFactor);
            float  reflExp = isInterop ? lerp(0.28, 0.88, dayFactor) : scale;
            outRgb = lerp(waterBase, skyRefl * reflExp, fresnel * 0.85)
                   + sunRad * (sunSpec * 0.42 * scale)
                   + float3(0.03, 0.05, 0.09) * (moonSpec * 0.30 * scale);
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

    // Distant emissive blocks & stamped torch/lantern pools (warm golden vs cool soul/sea-lantern cyan)
    if (isEmissive || blkL > 0.04) {
        const float3 emitTint   = isCoolEmit ? float3(0.45, 0.88, 1.00) : float3(1.00, 0.68, 0.28);
        const float  todWeight  = (dimId == 0u) ? lerp(1.0, 0.28, dayFactor) : 1.0;
        if (isEmissive) {
            // Direct full-block emitters (lava, glowstone, sea_lantern, lamps, magma, beacons): full brightness day & night
            float3 directCol = lerp(i.albedo, emitTint, 0.45);
            float  directMul = (dimId == 0u) ? lerp(2.55, 1.65, dayFactor) : 2.25;
            outRgb += directCol * (directMul * scale);
        } else {
            // Stamped thin emitters & 3x3 neighbor halos: softly visible at midday, warm/cool bright glow at night
            float blkPow = blkL * blkL;
            outRgb += (emitTint * (blkPow * 2.10) + i.albedo * emitTint * (blkL * 0.65)) * (todWeight * scale);
        }
    }

    o.color = float4(max(outRgb, 0.0), 1.0);
    return o;
}
