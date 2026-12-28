#include "lod_common.hlsli"

StructuredBuffer<LodQuad> g_QuadArena     : register(t0);
Texture2D<float>          g_ShadowMap     : register(t1);
Texture2D<float>          g_HeightClipmap : register(t2);
Texture2D<float4>         g_ColorClipmap    : register(t3);
Texture2D<uint>           g_NativeChunkMask : register(t4);

SamplerComparisonState g_ShadowCmp : register(s0);
SamplerState           g_LinearClp : register(s1);

struct VSOut {
    float4 clipPos   : SV_Position;
    float3 worldPos  : TEXCOORD0;
    float3 normal    : TEXCOORD1;
    float3 albedo    : TEXCOORD2;
    float4 lightData : TEXCOORD3; // x=skyLight, y=blockLight, z=ao, w=flags
    nointerpolation uint quadMeta : TEXCOORD4; // bits 0..5 = metaPayload (waterDepth*4 or grassSide=2)
};

// Pure deterministic 2D integer hash & smooth value noise (matches VibrantPT sky.hlsli CloudHash2/CloudValueNoise 1:1)
float LodHash2(float2 cell) {
    int2 ic = int2(floor(cell));
    uint h  = uint(ic.x * 374761393) ^ uint(ic.y * 668265263) ^ 0x9E3779B9u;
    h       = (h ^ (h >> 13u)) * 1274126177u;
    return float((h ^ (h >> 16u)) & 0xFFFFu) * (1.0 / 65535.0);
}

float LodValueNoise2D(float2 p) {
    float2 i = floor(p);
    float2 f = p - i;
    // Quintic C2-smooth Hermite removes grid-axis banding in reflected clouds and water ripples
    float2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    return lerp(lerp(LodHash2(i), LodHash2(i + float2(1.0, 0.0)), u.x),
                lerp(LodHash2(i + float2(0.0, 1.0)), LodHash2(i + float2(1.0, 1.0)), u.x), u.y);
}

float2 EvalOrganicWaveGrad(float2 p, float eps) {
    float hC = LodValueNoise2D(p);
    float hX = LodValueNoise2D(p + float2(eps, 0.0));
    float hZ = LodValueNoise2D(p + float2(0.0, eps));
    return float2(hX - hC, hZ - hC) * rcp(eps);
}

// Synchronized world-locked cloud shadow projection (1:1 density field parity with VibrantPT EvaluateBlockyCloudsEx!)
float EvaluateLodCloudShadow(float3 worldPos, float3 sunDir, float distToCam) {
    if ((g_VisualFlags.x & LOD_VFLAG_CLOUD_SHADOWS) == 0u || g_VisualParamsA.y <= 0.005) return 1.0;
    float mistFade = 1.0 - smoothstep(260.0, 960.0, distToCam);
    if (mistFade <= 0.005) return 1.0;
    float sunY    = max(sunDir.y, 0.22);
    float alt     = max(192.0 - worldPos.y, 8.0);
    float2 projXZ = worldPos.xz + sunDir.xz * (alt / sunY) + g_CloudParams.xy;
    // Match EvaluateBlockyCloudsEx lower deck: cellSize=10.0, macroScale=0.11, detailScale=0.21, frontScale=0.026
    float2 fp     = projXZ * (0.10 * max(g_CloudParams.z, 0.25));
    float2 cp     = fp * 0.5;
    float  front  = LodValueNoise2D(cp * 0.026 + float2(7.3, -11.4));
    float  coreD  = LodValueNoise2D(cp * 0.11);
    float  rimD   = LodValueNoise2D(fp * 0.21 + float2(19.3, 7.1));
    float  dens   = coreD * 0.78 + rimD * 0.22 + (front - 0.50) * 0.18;
    float  thBase = lerp(0.74, 0.34, saturate(g_CloudParams.w));
    float  thr    = lerp(thBase, min(thBase, 0.43), saturate(g_SkyZenith.w));
    float  occ    = smoothstep(thr - 0.05, thr + 0.11, dens);
    return 1.0 - occ * saturate(g_VisualParamsA.y) * mistFade * 0.58;
}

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
        deg.quadMeta  = 0u;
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
            deg.quadMeta  = 0u;
            return deg;
        }
    }

    float3 worldPos, nrm, alb;
    float skyL, blkL, ao;
    uint flags;
    UnpackLodQuadVertex(q, triVert, g_SecOriginBlocks, blockStep, worldPos, nrm, alb, skyL, blkL, flags, ao);

    VSOut o;
    float3 relPos = worldPos - g_CamPos.xyz;
    // Optional Planetary Curvature (OFF by default; strictly zero displacement inside fadeEnd!)
    if ((g_VisualFlags.x & LOD_VFLAG_CURVATURE) != 0u && g_VisualParamsA.z > 1e-8) {
        float curveD = max(0.0, length(relPos.xz) - max(g_ClipmapParams.z, 128.0));
        relPos.y -= curveD * curveD * g_VisualParamsA.z;
    }
    o.clipPos   = mul(float4(relPos, 1.0), g_ViewProj);
    // Reverse-Z depth nudge for quadtree parent fallback tiles (bit 4 of g_SecOriginBlocks.y)
    if ((secFlags & 0x10u) != 0u) {
        o.clipPos.z *= 0.996;
    }
    o.worldPos  = worldPos;
    o.normal    = nrm;
    o.albedo    = alb;
    o.lightData = float4(skyL, blkL, ao, float(flags));
    o.quadMeta  = (q.word1 >> 22u) & 0x3Fu;
    return o;
}

struct PSOut {
    float4 color       : SV_Target0;
    float  linearDepth : SV_Target1;
};

// Tier-1: 4-tap rotated PCF on texel-snapped orthographic sun shadow map (world-locked to g_ShadowOrigin!)
float SampleTier1Shadow(float3 worldPos, float3 N, float3 L) {
    float ndotl = max(dot(N, L), 0.0);
    float3 biasedRel = (worldPos + N * (0.35 + 1.15 * (1.0 - ndotl))) - g_ShadowOrigin.xyz;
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

// 1:1 Analytical Sky Reflection matching VibrantPT sky.hlsli (EvaluateSkyNoCloudsEx):
// Reproduces exact sunrise/sunset rose-pink & golden-peach twilight gradient, daytime cobalt gradient,
// Mie solar aureole/glare, and midnight slate-navy so LOD ocean water matches native VibrantPT water seamlessly!
float3 EvaluateLodWaterSkyRefl(float3 R, float3 sunDir, float sunEl, float rain) {
    float3 d       = normalize(R);
    float  up      = saturate(d.y);
    float  cosSun  = dot(d, sunDir);
    float  VdotSM1 = saturate(cosSun); VdotSM1 *= VdotSM1;
    float  VdotSM2 = VdotSM1 * VdotSM1;

    float dayT     = smoothstep(-0.04, 0.34, sunEl);
    float noonT    = smoothstep(0.14, 0.62, sunEl);
    float invNoon  = 1.0 - noonT;
    float nightF   = saturate((-sunEl - 0.02) / 0.14);
    float twilight = saturate(1.0 - abs(sunEl - 0.03) / 0.20) * smoothstep(-0.15, -0.02, sunEl) * (1.0 - 0.60 * rain);
    float sw       = 1.60;

    float3 dayZen  = max(g_SkyZenith.rgb, float3(0.02, 0.04, 0.08)) * float3(0.92, 1.02, 1.18);
    float3 dayHor  = lerp(max(g_SkyHorizon.rgb, float3(0.02, 0.03, 0.05)) * float3(1.08, 1.04, 1.06),
                          float3(1.38, 0.86, 0.50) * sw,
                          invNoon * (0.45 + 0.35 * VdotSM1) * (1.0 - 0.70 * rain));
    float3 dayMid  = lerp(dayZen * 1.18, dayHor * 0.98, 0.52);
    float  vGrad   = pow(max(1.0 - up, 0.0), 1.85);
    float  hGrad   = pow(max(1.0 - up, 0.0), 3.4);
    float3 daySky  = lerp(lerp(dayZen, dayMid, vGrad), dayHor, hGrad);

    float3 twiZen  = float3(0.036, 0.044, 0.235);
    float3 twiMid  = float3(0.340, 0.190, 0.285);
    float3 twiHor  = float3(1.120, 0.500, 0.215) * sw;
    float3 twiSun  = float3(1.480, 0.680, 0.220) * sw;
    float  twiUp1  = pow(max(1.0 - up, 0.0), 1.55);
    float  twiUp2  = pow(max(1.0 - up, 0.0), 3.2);
    float3 twiSky  = lerp(lerp(twiZen, twiMid, twiUp1), twiHor, twiUp2);
    twiSky         = lerp(twiSky, twiSun, twiUp2 * VdotSM1 * 0.72);
    float  twiPk   = max(twiSky.r, max(twiSky.g, twiSky.b));
    if (twiPk > 1.10) {
        float tL = dot(twiSky, float3(0.2126, 0.7152, 0.0722));
        twiSky   = lerp(twiSky, float3(tL * 1.18, tL * 0.88, tL * 0.68), saturate((twiPk - 1.10) * 0.35));
    }

    float3 nightZen = float3(0.0009, 0.0026, 0.0068);
    float3 nightMid = float3(0.0032, 0.0080, 0.0158);
    float3 nightHor = float3(0.0095, 0.0185, 0.0305);
    float  nUp1     = pow(max(1.0 - up, 0.0), 1.45);
    float  nUp2     = pow(max(1.0 - up, 0.0), 2.80);
    float3 nightSky = lerp(lerp(nightZen, nightMid, nUp1), nightHor, nUp2);

    float3 skyCol   = lerp(lerp(daySky, nightSky, nightF), twiSky, twilight * 0.92);
    skyCol         += dayMid * (VdotSM2 * 0.16 * dayT * (1.0 - rain));

    float  glareCos = saturate(cosSun);
    float  g2 = glareCos * glareCos; float g4 = g2 * g2; float g8 = g4 * g4;
    float  glare    = (0.075 * rcp(1.0 - 0.925 * g8) - 0.075) * (1.0 - 0.55 * rain);
    float3 glareCol = lerp(float3(0.38, 0.50, 0.66), float3(1.15, 0.88, 0.62) * sw, dayT);
    skyCol         += glareCol * (glare * lerp(0.28, 0.55, dayT) * (0.55 + 0.45 * hGrad));

    float  sLuma    = dot(skyCol, float3(0.2126, 0.7152, 0.0722));
    skyCol          = lerp(skyCol, float3(sLuma * 0.92, sLuma * 0.97, sLuma * 1.06), 0.55 * rain) * (1.0 - 0.35 * rain);
    return max(skyCol, 0.0);
}

// Crisp world-space blocky cloud reflection aligned 1:1 with VibrantPT's EvaluateBlockyCloudsEx grid
// (pure world-space: zero SSR edge/occlusion artifacts, zero domain-warped ovals, works at every camera angle!)
float3 ApplyLodCloudReflection(
    float3 originW,
    float3 reflDir,
    float3 skyRefl,
    float  dayFactor,
    float  twilightW,
    float  rain,
    float3 sunRad,
    float3 skyBase
) {
    if (reflDir.y <= 0.025) return skyRefl;
    float alt = max(192.0 - originW.y, 12.0);
    float tC  = alt / reflDir.y;
    if (tC > 2600.0) return skyRefl;

    // Match VibrantPT's quantized blocky cloud cell grid (cellSize=10.0, coarse 2x2 macro + 1x1 fine rim)
    float2 projXZ = originW.xz + reflDir.xz * tC + g_CloudParams.xy;
    float2 gridP  = projXZ * (0.10 * max(g_CloudParams.z, 0.25));
    float2 fineC  = floor(gridP) + 0.5;
    float2 crseC  = floor(gridP * 0.5) + 0.5;

    float  front  = LodValueNoise2D(crseC * 0.026 + float2(7.3, -11.4));
    float  coreD  = LodValueNoise2D(crseC * 0.11);
    float  rimD   = LodValueNoise2D(fineC * 0.21 + float2(19.3, 7.1));
    float  dens   = coreD * 0.78 + rimD * 0.22 + (front - 0.50) * 0.18;
    float  thBase = lerp(0.74, 0.34, saturate(g_CloudParams.w));
    float  thr    = lerp(thBase, min(thBase, 0.43), rain);

    // Subtle distance anti-aliasing on cell edges so far horizon water never shimmers while near/mid bay stays crisp & blocky
    float  edgeSoft = lerp(0.018, 0.075, smoothstep(260.0, 1400.0, tC));
    float  cAlpha   = smoothstep(thr - edgeSoft, thr + edgeSoft, dens) * (1.0 - smoothstep(1150.0, 2450.0, tC));
    if (cAlpha <= 0.01) return skyRefl;

    // Match EvaluateSingleCloudDeck sunlit underside brightness & twilight rose-peach tint!
    float  sunCore    = saturate((dens - thr) * 3.2);
    float3 dayCloud   = lerp(skyBase * 0.96 + float3(0.14, 0.16, 0.20),
                             float3(0.95, 0.97, 1.00) + sunRad * 0.28,
                             0.54 + 0.26 * sunCore) * (1.0 - 0.40 * rain);
    float3 twiCloud   = lerp(float3(0.42, 0.26, 0.34), float3(1.18, 0.64, 0.42), 0.35 + 0.45 * sunCore) * (1.0 - 0.45 * rain);
    float3 nightCloud = float3(0.010, 0.015, 0.028) * (1.0 - 0.35 * rain);
    float3 litCloud   = lerp(dayCloud, twiCloud, twilightW * 0.85);
    float3 cloudCol   = lerp(nightCloud, litCloud, max(dayFactor, twilightW * 0.65));
    float  angleFade  = lerp(0.55, 0.88, smoothstep(0.03, 0.28, reflDir.y));
    return lerp(skyRefl, cloudCol, cAlpha * angleFade);
}

// High-resolution pure world-space heightfield reflection for LOD water using t2/t3 1024x1024 clipmaps (0 SSR!)
bool TraceLodWaterHeightfieldRefl(
    float3 originW,
    float3 reflDir,
    float3 sunDir,
    float  dayFactor,
    float  nightFactor,
    float  rain,
    float3 sunRad,
    float3 effSkyBase,
    float3 skyReflCol,
    float  hdrScale,
    float  reflExp,
    out float3 outReflCol
) {
    outReflCol = skyReflCol;
    if (reflDir.y <= 0.005) return false;
    uint clipW = 512u, clipH = 512u;
    g_HeightClipmap.GetDimensions(clipW, clipH);
    float clipDimF = max(float(clipW), 256.0);
    float invDimF  = rcp(clipDimF);
    int   clipMaxI = int(clipW) - 1;

    float clipSize = max(g_ClipmapParams.x, 64.0);
    float invClip  = rcp(clipSize);
    float3 dir     = normalize(float3(reflDir.x, max(reflDir.y, 0.010), reflDir.z));
    static const float kSteps[20] = {
        3.0, 7.0, 12.0, 19.0, 28.0, 40.0, 56.0, 78.0, 106.0, 144.0,
        192.0, 255.0, 335.0, 435.0, 560.0, 715.0, 905.0, 1135.0, 1410.0, 1740.0
    };
    float tLo = 0.0;
    float tHi = 0.0;
    bool  hit = false;
    [unroll] for (uint si = 0u; si < 20u; ++si) {
        float  t = kSteps[si];
        float3 p = originW + dir * t;
        float2 uv = (p.xz - g_ShadowParams.zw) * invClip;
        if (uv.x <= 0.01 || uv.x >= 0.99 || uv.y <= 0.01 || uv.y >= 0.99) break;
        float rawH = g_HeightClipmap.SampleLevel(g_LinearClp, uv, 0);
        if (rawH <= 1e-4) { tLo = t; continue; }
        float mapH = rawH * 1023.0 - 64.0;
        if (mapH >= p.y && mapH > originW.y + 0.65) {
            tHi = t;
            hit = true;
            break;
        }
        tLo = t;
    }
    if (!hit) return false;

    // 3-step binary search refines exact cliff/mountain surface intersection (eliminates near-shore water self-rejection!)
    [unroll] for (uint bi = 0u; bi < 3u; ++bi) {
        float  tMid  = 0.5 * (tLo + tHi);
        float3 pMid  = originW + dir * tMid;
        float2 uvMid = (pMid.xz - g_ShadowParams.zw) * invClip;
        float  rawM  = g_HeightClipmap.SampleLevel(g_LinearClp, clamp(uvMid, 0.002, 0.998), 0);
        float  mapM  = rawM * 1023.0 - 64.0;
        if (rawM > 1e-4 && mapM >= pMid.y && mapM > originW.y + 0.65) {
            tHi = tMid;
        } else {
            tLo = tMid;
        }
    }
    float  tHit  = tHi;
    float  cellW = max(clipSize * invDimF, 1.0);
    // Nudge 0.45 texel into the intersected landform along dir.xz so shoreline cliff bases never sample adjacent water!
    float2 dirXZLen = dir.xz * rcp(max(length(dir.xz), 1e-3));
    float3 hitW     = originW + dir * tHit;
    float2 hitUv    = (hitW.xz + dirXZLen * (cellW * 0.45) - g_ShadowParams.zw) * invClip;
    if (hitUv.x <= 0.01 || hitUv.x >= 0.99 || hitUv.y <= 0.01 || hitUv.y >= 0.99) return false;
    int2   texPx = clamp(int2(floor(hitUv * clipDimF)), int2(0, 0), int2(clipMaxI, clipMaxI));
    float4 ctPt  = g_ColorClipmap.Load(int3(texPx, 0));
    if (ctPt.a < 0.05 || ctPt.a > 0.90) {
        // Fallback: probe 1 full texel further into landform for steep vertical cliff walls
        float2 deepUv = clamp((hitW.xz + dirXZLen * (cellW * 1.15) - g_ShadowParams.zw) * invClip, 0.002, 0.998);
        int2   deepPx = clamp(int2(floor(deepUv * clipDimF)), int2(0, 0), int2(clipMaxI, clipMaxI));
        ctPt = g_ColorClipmap.Load(int3(deepPx, 0));
        if (ctPt.a < 0.05 || ctPt.a > 0.90) return false;
        hitUv = deepUv;
    }
    float4 ctLin = g_ColorClipmap.SampleLevel(g_LinearClp, hitUv, 0);
    // Avoid bilinear mixing with water/empty texels on sharp cliff silhouettes
    float3 hitAlbRgb = (ctLin.a > 0.85 || ctLin.a < 0.15) ? ctPt.rgb : ctLin.rgb;

    // 2-tap slope normal from height clipmap for realistic mountain/cliff/island shading
    float hC = g_HeightClipmap.SampleLevel(g_LinearClp, hitUv, 0) * 1023.0 - 64.0;
    float hR = g_HeightClipmap.SampleLevel(g_LinearClp, clamp(hitUv + float2(invDimF, 0.0), 0.002, 0.998), 0) * 1023.0 - 64.0;
    float hD = g_HeightClipmap.SampleLevel(g_LinearClp, clamp(hitUv + float2(0.0, invDimF), 0.002, 0.998), 0) * 1023.0 - 64.0;
    float3 hN     = normalize(float3(hC - hR, max(cellW * 0.85, 2.0), hC - hD));
    float  hNdotL = max(dot(hN, sunDir), 0.0);
    float  hFace  = lerp(0.76, 1.00, saturate(hN.y));
    // Steep cliff walls store top-of-peak grass/tree green in the 2D color clipmap — correct steep green slopes
    // to natural stone-grey cliff rock so off-screen fallback reflections never paint neon-green blobs under grey peaks!
    float  steepW   = smoothstep(0.84, 0.42, hN.y);
    float  greenTop = saturate((hitAlbRgb.g - max(hitAlbRgb.r, hitAlbRgb.b) * 0.95) * 4.5);
    float3 cliffRgb = lerp(hitAlbRgb, float3(0.42, 0.43, 0.45), steepW * greenTop * 0.82);
    float3 albLin   = saturate(cliffRgb) * saturate(cliffRgb);
    // Match terrain reflection luminance cleanly to skyRefl exposure (eliminates overly dark reflected mountains!)
    float  terrReflScale = lerp(hdrScale, max(hdrScale * 1.40, reflExp * 0.62), dayFactor);
    float3 hLit   = albLin * (sunRad * (hNdotL * 0.94 * dayFactor) +
                              effSkyBase * (hFace * lerp(0.20, 0.64, dayFactor)) +
                              float3(0.008, 0.013, 0.022) * (nightFactor * 0.60)) * terrReflScale;
    // Preserve distant town/lava emissive glow in water reflections at night (point-sampled class tag only!)
    if (ctPt.a > 0.68 && ctPt.a < 0.82) {
        hLit += albLin * float3(1.00, 0.72, 0.36) * lerp(0.85, 1.85, nightFactor) * hdrScale;
    }
    // Distance-matched horizon aerial fade along reflection ray (matches translucent_composite.hlsl)
    float aerialT   = saturate(1.0 - exp(-max(tHit - 96.0, 0.0) * 0.00085));
    float grazeFade = smoothstep(0.006, 0.055, reflDir.y);
    float distFade  = 1.0 - smoothstep(950.0, 1520.0, tHit);
    float3 foggedHit = lerp(hLit, skyReflCol, aerialT * 0.68);
    outReflCol = lerp(skyReflCol, foggedHit, distFade * grazeFade * 0.95);
    return true;
}

PSOut PSLodTerrain(VSOut i) {
    PSOut o;
    float3 N = normalize(i.normal);
    // Exact per-chunk / per-subchunk live native chunk mask BEFORE Reverse-Z depth write:
    // Nudge 0.05 blocks inward along -N so shared chunk-border faces unambiguously belong to their own chunk.
    // Clips every settled native chunk (bit 31) and every actively-built/populated subchunk (bits 0..23):
    //   -> ZERO Realms void moats, ZERO near-camera LOD overlap, ZERO disappearing tall trees!
    if (g_NativeMaskParams.w != 0) {
        float3 maskWorld = i.worldPos - N * 0.05;
        int2   chunkXZ   = int2(floor(maskWorld.xz * (1.0 / 16.0)));
        int2   maskUv    = chunkXZ - g_NativeMaskParams.xy;
        if (maskUv.x >= 0 && maskUv.x < g_NativeMaskParams.z &&
            maskUv.y >= 0 && maskUv.y < g_NativeMaskParams.z) {
            uint cMask = g_NativeChunkMask.Load(int3(maskUv, 0));
            if ((cMask & 0x80000000u) != 0u) {
                clip(-1.0);
            } else if (cMask != 0u) {
                int subY = clamp(int(floor(maskWorld.y * (1.0 / 16.0))) + 4, 0, 23);
                if ((cMask & (1u << uint(subY))) != 0u) {
                    clip(-1.0);
                }
            }
        }
    }

    float3 relPos = i.worldPos - g_CamPos.xyz;
    float  dist   = length(relPos);
    o.linearDepth = dist;

    float3 V = -relPos * rcp(max(dist, 1e-4));
    float  sunLen = length(g_SunDir.xyz);
    float3 L = (sunLen > 1e-4) ? (g_SunDir.xyz * rcp(sunLen)) : float3(0.35, 0.85, 0.38);
    uint   dimId      = g_FlagsAndDim.y;
    uint   flags      = uint(round(i.lightData.w));
    uint   vFlags     = g_VisualFlags.x;
    bool   isWater    = (flags & SPAN_FLAG_WATER) != 0u;
    bool   isFoliage  = (flags & SPAN_FLAG_FOLIAGE) != 0u;
    bool   isEmissive = (flags & SPAN_FLAG_EMISSIVE) != 0u;
    bool   isCoolEmit = (flags & SPAN_FLAG_COOL_LIGHT) != 0u;
    bool   isDither   = (vFlags & LOD_VFLAG_DITHER_TRACER) != 0u;

    float3 surfAlb    = i.albedo;
    // Live GPU biome-relative encrypted-pack grade across DL0..DL5 (0 extra VRAM, 0 pop, preserves biome diversity!)
    if (dimId == 0u && !isWater && !isEmissive) {
        // Strict green-vegetative chroma guard prevents submerged sand/shoreline/stone cells from ever getting grassShift
        const bool isGreenishGrass = (surfAlb.g >= surfAlb.r * 0.72 && surfAlb.g > surfAlb.b * 1.15);
        const bool isGrassSurf = ((i.quadMeta == 1u || i.quadMeta == 2u) && N.y > 0.5 && !isFoliage && isGreenishGrass);
        if (isGrassSurf && g_VisualFlags.y != 0u) {
            uint pG = g_VisualFlags.y;
            float3 shG = clamp(float3(float((pG >> 16u) & 255u), float((pG >> 8u) & 255u), float(pG & 255u)) * (1.0 / 200.0) + 0.5, 0.65, 1.30);
            surfAlb = clamp(surfAlb * (shG * shG), 0.0, 1.0);
        } else if (isFoliage && g_VisualFlags.z != 0u) {
            float fMax = max(surfAlb.r, max(surfAlb.g, surfAlb.b));
            float fMin = min(surfAlb.r, min(surfAlb.g, surfAlb.b));
            float fSat = (fMax > 1e-4) ? ((fMax - fMin) / fMax) : 0.0;
            if (surfAlb.g >= surfAlb.r * 0.78 && fSat >= 0.10) {
                uint pF = g_VisualFlags.z;
                float3 shF = clamp(float3(float((pF >> 16u) & 255u), float((pF >> 8u) & 255u), float(pF & 255u)) * (1.0 / 200.0) + 0.5, 0.65, 1.25);
                surfAlb = clamp(surfAlb * lerp(float3(1.0, 1.0, 1.0), shF * shF, 0.75), 0.0, 1.0);
            }
        }
    }
    float  detailFade = 1.0 - smoothstep(180.0, 650.0, dist);
    float3 sampleW    = isDither ? (floor(i.worldPos * 16.0) * (1.0 / 16.0)) : i.worldPos;
    float  velvetRim  = 0.0;
    float  snowGlint  = 0.0;

    // Procedural Biome Grass, Wildflowers & Micro-Surface Relief (distance-faded past DL2, zero extra VRAM)
    if (!isWater && !isEmissive && detailFade > 0.01) {
        const bool isGrassTop = (dimId == 0u && i.quadMeta == 2u && N.y > 0.5 && !isFoliage &&
                                 surfAlb.g >= surfAlb.r * 0.72 && surfAlb.g > surfAlb.b * 1.15);
        const float maxAlb    = max(surfAlb.r, max(surfAlb.g, surfAlb.b));
        const float minAlb    = min(surfAlb.r, min(surfAlb.g, surfAlb.b));
        const float albSat    = (maxAlb > 1e-4) ? ((maxAlb - minAlb) / maxAlb) : 0.0;

        if ((vFlags & LOD_VFLAG_PROC_FLORA) != 0u && isGrassTop) {
            float floraFade   = 1.0 - smoothstep(100.0, 520.0, dist);
            float stippleFade = 1.0 - smoothstep(110.0, 420.0, dist);
            float2 gCell = floor(sampleW.xz * 2.0);
            float  tuftN = LodHash2(gCell);
            float  macro = LodValueNoise2D(sampleW.xz * 0.16);
            // Higher-contrast grass-tuft height shading + world-locked dark-green grass-blade micro-stipple (110m -> 420m)
            surfAlb *= lerp(1.0, (0.85 + 0.28 * tuftN) * (0.90 + 0.20 * macro), max(detailFade, floraFade));
            float bladeHash = LodHash2(gCell + float2(37.1, -91.3));
            float bladeMask = step(0.62, bladeHash) * stippleFade;
            surfAlb = lerp(surfAlb, surfAlb * float3(0.84, 0.91, 0.82), bladeMask * 0.22);
            velvetRim = pow(1.0 - saturate(dot(N, V)), 2.8) * saturate(dot(-V, L) * 0.5 + 0.5) * max(detailFade, floraFade) * 0.34;

            // Coherent 2x2 block wildflower / clover / grass-tuft patches (visible across 100m -> 520m)
            float2 patchCell = floor(sampleW.xz * 0.5);
            float  pHash     = LodHash2(patchCell + float2(71.3, -37.9));
            float  subHash   = LodHash2(floor(sampleW.xz) + float2(-23.1, 51.7));
            if (floraFade > 0.01 && pHash > 0.875 && subHash > 0.42) {
                float fVar = frac(pHash * 173.7);
                float3 flowerCol = float3(0.96, 0.86, 0.22); // Dandelion / buttercup cluster
                if (surfAlb.r > surfAlb.g * 0.96) {
                    flowerCol = float3(0.68, 0.58, 0.24);    // Savanna golden dry grass tuft
                } else if (surfAlb.g > 0.34 && surfAlb.r > 0.28) {
                    flowerCol = (fVar > 0.42) ? float3(0.96, 0.58, 0.74) : float3(0.98, 0.94, 0.96); // Cherry / meadow petals
                } else if (fVar > 0.72) {
                    flowerCol = float3(0.90, 0.22, 0.18);    // Poppy / rose cluster
                } else if (fVar > 0.44) {
                    flowerCol = float3(0.42, 0.68, 0.98);    // Cornflower / azure cluster
                } else if (fVar > 0.26) {
                    flowerCol = surfAlb * 1.38;              // Bright clover / tall-grass highlight tuft
                }
                surfAlb = lerp(surfAlb, flowerCol, floraFade * 0.72);
            }
        }

        if ((vFlags & LOD_VFLAG_MICRO_DETAIL) != 0u) {
            if (isFoliage) {
                // Leafy canopy dappling
                float dap = LodValueNoise2D(sampleW.xz * 0.55 + sampleW.yy * 0.35);
                surfAlb *= lerp(1.0, 0.84 + 0.30 * dap, detailFade);
            } else if (abs(N.y) < 0.5) {
                // Horizontal sedimentary cliff strata on steep stone / terracotta walls
                float strata = sin(sampleW.y * 1.45 + LodValueNoise2D(sampleW.xz * 0.08) * 3.0) * 0.5 + 0.5;
                float grain  = LodValueNoise2D(float2(sampleW.x + sampleW.z, sampleW.y) * 0.75);
                surfAlb *= lerp(1.0, 0.88 + 0.18 * strata + 0.08 * (grain - 0.5), detailFade);
            } else if (N.y > 0.5 && maxAlb > 0.68 && albSat < 0.12) {
                // Snow micro-sparkle
                float spk = LodHash2(floor(sampleW.xz * 3.0) + float2(13.1, 29.7));
                snowGlint = step(0.972, spk) * detailFade * 0.42;
            } else if (N.y > 0.5 && surfAlb.r > 0.42 && surfAlb.g > 0.35 && surfAlb.b < 0.35 && !isGrassTop) {
                // Wind-swept sand ripples
                float rip = sin(sampleW.x * 1.35 + sampleW.z * 0.85 + LodValueNoise2D(sampleW.xz * 0.12) * 2.5);
                surfAlb *= lerp(1.0, 0.96 + 0.06 * rip, detailFade);
            }
        }
    }

    // Classic Minecraft directional face shading + macro-AO + skylight valley darkening
    // Lift -Y underside faceShade to 0.68 so floating airship hulls & bridges match VibrantPT's ground-bounce GI!
    float faceShade = (N.y > 0.5) ? 1.00 : ((N.y < -0.5) ? 0.68 : ((abs(N.x) > 0.5) ? 0.86 : 0.78));
    float skyL  = i.lightData.x;
    float blkL  = i.lightData.y;
    float ao    = lerp(0.58, 1.00, i.lightData.z);
    if (isFoliage) {
        // Canopy self-shadowing contrast matching native ray-traced multi-layer leaves (dark shadowed backs + crisp sunlit tops)
        ao *= (N.y > 0.5) ? 0.92 : ((N.y < -0.5) ? 0.58 : 0.70);
    }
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
            shadowVis = lerp(1.0, SampleTier2HeightfieldShadow(i.worldPos, normalize(float3(0.45, 0.75, 0.48))), 0.65);
        } else {
            shadowVis = lerp(0.55, 1.0, ao);
        }
    }

    // Match VibrantPT linear HDR radiance (~0.37x in interop) or standalone Vibrant Visuals pre-exposure (~0.25x tunable)
    const bool  isInterop   = (g_FlagsAndDim.x & LOD_FLAG_VIBRANTPT_SCALE) != 0u;
    const float scale       = (g_CamPos.w > 0.001) ? g_CamPos.w : (isInterop ? 0.37 : 0.25);
    const float rain        = saturate(g_SkyZenith.w);
    const float sunEl       = g_SunDir.w;
    const float dayFactor   = smoothstep(-0.08, 0.18, sunEl);
    const float nightFactor = 1.0 - dayFactor;
    const float cloudShadow = (dimId == 0u && dayFactor > 0.01) ? EvaluateLodCloudShadow(i.worldPos, L, dist) : 1.0;
    const float effSunVis   = shadowVis * cloudShadow;

    float3 outRgb = float3(0.0, 0.0, 0.0);
    if (dimId == 0u) {
        float3 sunRad     = max(g_SunRadiance.rgb, float3(0.0, 0.0, 0.0)) * (1.0 - 0.72 * rain);
        float3 skyBase    = max(lerp(g_SkyHorizon.rgb, g_SkyZenith.rgb, 0.42), float3(0.0, 0.0, 0.0));
        float  skyLuma    = dot(skyBase, float3(0.2126, 0.7152, 0.0722));
        float3 overcast   = lerp(skyBase, float3(skyLuma * 0.90, skyLuma * 0.95, skyLuma * 1.04), 0.55 * rain) * (1.0 - 0.32 * rain);
        float3 nightSkyC  = float3(0.006, 0.011, 0.020) * (1.0 - 0.35 * rain);
        float3 effSkyBase = lerp(min(overcast, nightSkyC * 2.2), overcast, dayFactor);
        float3 effZenith  = lerp(nightSkyC * 1.6, max(g_SkyZenith.rgb, float3(0.06, 0.14, 0.30)) * (1.0 - 0.35 * rain), dayFactor);

        float  inShadW    = 1.0 - saturate(ndotl * effSunVis * dayFactor * 2.4);
        // Gate warm sun-bounce out of deeply shadowed tree backs while preserving warm ground bounce on vertical walls/builds!
        float3 warmBounce = float3(1.06, 1.02, 0.92) * ((isFoliage ? 0.14 : 0.19) * dayFactor * (1.0 - 0.75 * rain) * lerp(0.55, 1.0, cloudShadow) * (1.0 - inShadW * (isFoliage ? 0.72 : 0.30)));
        // Shadowed foliage receives cool blue zenith-sky indirect fill; non-foliage walls stay truer to material hue (e.g. red wool!)
        float3 shadowSky  = lerp(effSkyBase, effZenith, inShadW * (isFoliage ? 0.72 : 0.28) * dayFactor * (1.0 - 0.55 * rain));
        float3 skyAmb     = shadowSky * (0.26 + 0.74 * skyL) + sunRad * warmBounce;

        float3 moonDir    = (sunEl < 0.0 && L.y > 0.05) ? L : normalize(float3(-L.x, max(-L.y, 0.18), -L.z));
        float  moonNdotL  = max(dot(N, moonDir), 0.0);
        // Match VibrantPT live phase-scaled moonlight + neutral night ambient floor (indirect_spec.hlsl:175-218 parity)
        // Native VibrantPT applies moonlight & baseAmb without the 0.37x daytime scale, keeping unlit night grass emerald-teal!
        float  nightComp  = isInterop ? rcp(max(scale, 0.20)) : 1.0;
        float3 moonRad    = max(g_SunRadiance.rgb * (1.0 - 0.68 * rain), float3(0.022, 0.032, 0.048));
        float  folSss     = isFoliage ? (max(-dot(N, L), 0.0) * 0.24 * effSunVis * dayFactor) : 0.0;
        float  sunGain    = isFoliage ? 1.10 : 1.34;
        float3 directSun  = surfAlb * sunRad * ((ndotl + velvetRim + folSss) * effSunVis * sunGain * dayFactor);
        float3 directMoon = surfAlb * moonRad * (moonNdotL * (0.45 + 0.55 * skyL) * faceShade * ao * nightFactor * 0.72 * nightComp);

        // 1.2 Complementary Shadow Tinting (strong blue shadows on daytime foliage dark sides; softer on non-foliage walls!)
        float  sPeak      = max(sunRad.r, max(sunRad.g, sunRad.b));
        float3 sNorm      = (sPeak > 1e-4) ? (sunRad * rcp(sPeak)) : float3(1.0, 0.95, 0.85);
        float3 compT      = clamp(float3(1.22, 1.16, 1.28) - sNorm * float3(0.50, 0.24, 0.12), 0.62, 1.38);
        float3 blueShad   = isDither ? (compT * float3(0.76, 0.92, 1.28)) : (compT * float3(0.86, 0.95, 1.16));
        float  shadTintW  = inShadW * (isFoliage ? 0.80 : 0.30) * (1.0 - 0.45 * rain) * dayFactor;
        // Deeper shadow ambient on daytime foliage dark sides + balanced non-foliage terrain/building ambient
        float  dayAmbGain = isFoliage ? lerp(0.56, 0.36, inShadW) : lerp(0.66, 0.54, inShadW);
        float3 dayAmb     = surfAlb * skyAmb * lerp(float3(1.0, 1.0, 1.0), blueShad, shadTintW) * (faceShade * ao * dayAmbGain * dayFactor);
        float3 nightHemi  = (float3(0.0052, 0.0102, 0.0175) * (0.30 + 0.70 * skyL) + float3(0.0042, 0.0056, 0.0064)) * (1.0 - 0.32 * rain);
        float3 nightAmb   = surfAlb * nightHemi * (faceShade * ao * (isFoliage ? 0.78 : 1.00) * nightFactor * nightComp);
        // Chromatic shadow terminator enrichment at the light-shadow boundary (matches composite.hlsl g_ArtColorA.z!)
        if (!isFoliage && dayFactor > 0.05) {
            float termW = smoothstep(0.0, 0.26, ndotl) * (1.0 - smoothstep(0.14, 0.42, ndotl)) * effSunVis * dayFactor;
            directSun  *= lerp(float3(1.0, 1.0, 1.0), float3(1.08, 0.98, 0.90), termW * 0.45);
        }
        outRgb = (directSun + directMoon + dayAmb + nightAmb + sunRad * (snowGlint * effSunVis * dayFactor)) * scale;

        if (isWater) {
            // Non-periodic quintic gradient-noise wave normals with Nyquist pixel-footprint damping
            // (completely eliminates repeating parallel corduroy stripes from high altitude and across wide bays!)
            float3 wN = N;
            if ((vFlags & LOD_VFLAG_WATER_RIPPLES) != 0u && N.y > 0.5) {
                float2 ddxXZ  = ddx(i.worldPos.xz);
                float2 ddyXZ  = ddy(i.worldPos.xz);
                float  pxFoot = max(max(length(ddxXZ), length(ddyXZ)), 0.02);
                float  swAtt  = exp(-pow(pxFoot * 0.22, 2.0)) * (1.0 - smoothstep(280.0, 820.0, dist));
                float  o1Att  = exp(-pow(pxFoot * 0.78, 2.0)) * (1.0 - smoothstep(120.0, 340.0, dist));
                float  o2Att  = exp(-pow(pxFoot * 1.65, 2.0)) * (1.0 - smoothstep(64.0,  175.0, dist));
                if (swAtt > 0.005 || o1Att > 0.005 || o2Att > 0.005) {
                    float2 wCoord = (isDither && dist < 96.0) ? sampleW.xz : i.worldPos.xz;
                    float2 wt = wCoord - floor(wCoord * (1.0 / 256.0)) * 256.0;
                    float  tW = g_VisualParamsA.x * 1.15;
                    float2 grad = float2(0.0, 0.0);
                    // Octave 0: organic non-periodic broad swell (rotated frame 0)
                    if (swAtt > 0.005) {
                        float2 p0 = float2(wt.x * 0.145 + wt.y * 0.085, -wt.x * 0.085 + wt.y * 0.145) + float2(tW * 0.22, -tW * 0.16);
                        float2 g0 = EvalOrganicWaveGrad(p0, 0.12);
                        grad += float2(g0.x * 0.86 - g0.y * 0.51, g0.x * 0.51 + g0.y * 0.86) * (0.48 * swAtt);
                    }
                    // Octave 1: mid ripples (incommensurate rotated frame 1)
                    if (o1Att > 0.005) {
                        float2 p1 = float2(wt.x * 0.42 - wt.y * 0.26, wt.x * 0.26 + wt.y * 0.42) + float2(-tW * 0.46, tW * 0.34);
                        float2 g1 = EvalOrganicWaveGrad(p1, 0.14);
                        grad += float2(g1.x * 0.85 + g1.y * 0.53, -g1.x * 0.53 + g1.y * 0.85) * (0.64 * o1Att);
                    }
                    // Octave 2: fine near-seam wavelets (incommensurate rotated frame 2)
                    if (o2Att > 0.005) {
                        float2 p2 = float2(wt.x * 0.72 + wt.y * 0.96, -wt.x * 0.96 + wt.y * 0.72) + float2(tW * 0.68, tW * 0.52);
                        float2 g2 = EvalOrganicWaveGrad(p2, 0.16);
                        grad += float2(g2.x * 0.60 - g2.y * 0.80, g2.x * 0.80 + g2.y * 0.60) * (0.42 * o2Att);
                    }
                    float amp = 0.044 * (1.0 - 0.35 * rain);
                    wN = normalize(float3(grad.x * amp, 1.0, grad.y * amp));
                }
            }

            float3 R        = reflect(-V, wN);
            if (R.y < 0.015) {
                R = normalize(float3(R.x, 0.015, R.z));
            }
            float3 hvRaw    = L + V;
            float  hvLen    = length(hvRaw);
            float3 H        = (hvLen > 1e-4) ? (hvRaw * rcp(hvLen)) : wN;
            float3 hmRaw    = moonDir + V;
            float  hmLen    = length(hmRaw);
            float3 Hmoon    = (hmLen > 1e-4) ? (hmRaw * rcp(hmLen)) : wN;
            // Match VibrantPT Schlick Fresnel (F0=0.02, pow5 + grazing lift) 1:1 across the native<->LOD seam!
            float  omvW     = saturate(1.0 - saturate(dot(wN, V)));
            float  omvW2    = omvW * omvW;
            float  fresnel  = saturate(0.02 + 0.98 * (omvW2 * omvW2 * omvW) + (omvW2 * omvW2) * 0.22);
            float  twiWaterW = smoothstep(-0.08, 0.04, sunEl) * (1.0 - smoothstep(0.08, 0.28, sunEl));
            float  ndhSun   = max(dot(wN, H), 0.0);
            float  sunSpec  = (pow(ndhSun, 132.0) + pow(ndhSun, 22.0) * (0.14 * twiWaterW)) * effSunVis * (1.0 - 0.78 * rain) * dayFactor;
            float  moonSpec = pow(max(dot(wN, Hmoon), 0.0), 48.0) * (1.0 - 0.78 * rain) * nightFactor;

            // Physically scaled water body matching native translucent_composite.hlsl (with clean shallow turquoise transition)
            float  waterDepth = max(float(i.quadMeta) * 0.25, 0.25);
            // Subtle biome water hue extracted from clean blue/teal water albedo (never green grass contamination!)
            float3 biomeWTint = (surfAlb.b >= surfAlb.r * 1.15 && surfAlb.b >= surfAlb.g * 0.85)
                ? clamp(float3(0.82, 0.96, 1.04) * lerp(float3(1.0, 1.0, 1.0), surfAlb * rcp(max(surfAlb.b, 0.08)), 0.25), 0.65, 1.15)
                : float3(0.86, 0.98, 1.06);
            float3 bodyLight  = max((effSkyBase * 0.74 + sunRad * (0.26 * effSunVis * dayFactor)), float3(0.018, 0.026, 0.036)) * (1.0 - 0.30 * rain);
            float3 dayDeep    = float3(0.018, 0.062, 0.088) * biomeWTint * bodyLight * (isInterop ? 0.72 : scale * 2.0);
            float3 dayShallow = float3(0.024, 0.095, 0.112) * biomeWTint * bodyLight * (isInterop ? 0.78 : scale * 2.0);
            float3 nightBody  = float3(0.0005, 0.0012, 0.0026) * (1.0 - 0.30 * rain);
            float3 dayBody    = ((vFlags & LOD_VFLAG_WATER_ABSORPTION) != 0u)
                ? lerp(dayShallow, dayDeep, saturate(1.0 - exp(-waterDepth * 0.36)))
                : (float3(0.020, 0.068, 0.092) * biomeWTint * bodyLight * (isInterop ? 0.72 : scale * 2.0));
            float3 waterBody  = lerp(nightBody, dayBody, dayFactor) * lerp(1.0, 0.76, twiWaterW);
            float3 waterBase  = waterBody;

            // Subtle shallow sandy/pebble seabed translucency (waterDepth <= 3.5 blocks) with physically balanced Beer-Lambert
            // absorption matching native translucent_composite.hlsl (zero green-biased bedTint, zero bright lime rings!)
            if ((vFlags & LOD_VFLAG_WATER_ABSORPTION) != 0u && waterDepth <= 3.5) {
                float3 bedTint   = float3(0.24, 0.22, 0.17);
                float3 bedLight  = (effSkyBase * 0.56 + sunRad * (0.42 * effSunVis * dayFactor)) * lerp(0.08, 1.0, dayFactor);
                float3 bedAbsorb = exp(-waterDepth * float3(0.42, 0.18, 0.12));
                float  shallowW  = smoothstep(3.5, 0.25, waterDepth);
                float3 bedCol    = bedTint * bedLight * bedAbsorb * scale;
                waterBase        = lerp(waterBase, lerp(waterBase, bedCol, 0.55), shallowW * (1.0 - 0.35 * rain));
            }

            // Distance-faded white shoreline foam on shallow coastal water (depth <= 1.25 blocks, dist < 440m)
            if ((vFlags & LOD_VFLAG_WATER_ABSORPTION) != 0u && waterDepth <= 1.25 && dist < 440.0) {
                float shoreFade = (1.0 - smoothstep(140.0, 440.0, dist)) * smoothstep(1.30, 0.35, waterDepth);
                float foamN     = LodValueNoise2D(i.worldPos.xz * 1.25 + float2(g_VisualParamsA.x * 0.45, -g_VisualParamsA.x * 0.30));
                float foamAmt   = smoothstep(0.56, 0.82, foamN) * shoreFade * 0.36 * lerp(0.18, 1.0, dayFactor);
                waterBase       = lerp(waterBase, float3(0.75, 0.84, 0.90) * scale * (0.55 + 0.45 * effSunVis), foamAmt);
            }

            // 1:1 VibrantPT sky & cloud reflection exposure (1.0x HDR in interop, matching translucent_composite.hlsl!)
            float  twilightReflW = saturate(1.0 - abs(sunEl - 0.03) / 0.20) * smoothstep(-0.15, -0.02, sunEl) * (1.0 - 0.60 * rain);
            float3 skyRefl       = EvaluateLodWaterSkyRefl(R, L, sunEl, rain);
            float  reflExp       = isInterop ? 1.0 : scale;
            float3 scaledSkyRefl = skyRefl * reflExp;
            float3 envRefl       = scaledSkyRefl;
            if ((vFlags & LOD_VFLAG_WATER_REFLECTIONS) != 0u) {
                float3 skyWithClouds = ApplyLodCloudReflection(i.worldPos, R, skyRefl, dayFactor, twilightReflW, rain, sunRad, effSkyBase) * reflExp;
                float3 terrRefl;
                envRefl = TraceLodWaterHeightfieldRefl(i.worldPos, R, L, dayFactor, nightFactor, rain, sunRad, effSkyBase, skyWithClouds, scale, reflExp, terrRefl)
                    ? terrRefl : skyWithClouds;
            }
            outRgb = lerp(waterBase, envRefl, fresnel)
                   + sunRad * (sunSpec * (isInterop ? 1.15 : (0.52 * scale)))
                   + float3(0.03, 0.05, 0.09) * (moonSpec * 0.26 * scale);
        }
    } else if (dimId == 1u) {
        // Nether warm cavern bounce + directional rock relief
        float3 netherAmb = float3(0.28, 0.10, 0.08) * (0.55 + 0.45 * faceShade) * ao;
        outRgb = (surfAlb * netherAmb) * scale;
    } else {
        // End pale violet skylight + crisp island silhouettes
        float3 endAmb = float3(0.22, 0.19, 0.28) * (0.50 + 0.50 * faceShade) * ao * shadowVis;
        outRgb = (surfAlb * endAmb) * scale;
    }

    // Distant emissive blocks & 2.5D BFS local light pools (warm golden vs cool soul/sea-lantern cyan)
    const bool  glowBoost = (vFlags & LOD_VFLAG_EMISSIVE_GLOW) != 0u;
    const float headroom  = glowBoost ? lerp(1.55, 1.05, dayFactor) : 1.0;
    const float todWeight = (dimId == 0u) ? lerp(1.0, 0.25, dayFactor) : 1.0;
    if (isEmissive || blkL > 0.01) {
        const float3 emitTint = isCoolEmit ? float3(0.45, 0.88, 1.00) : float3(1.00, 0.74, 0.30);
        if (isEmissive) {
            float3 directCol = lerp(surfAlb, emitTint, 0.62);
            float  directMul = (dimId == 0u) ? lerp(2.25, 1.55, dayFactor) : 2.20;
            outRgb += directCol * (directMul * headroom * scale);
        } else {
            // Albedo-lit 2.5D BFS warm/cool light pools: calibrated to match native night torchlight pools on grass & roads!
            float3 poolAlbedo = max(surfAlb, float3(0.05, 0.05, 0.04));
            float3 litPool    = poolAlbedo * emitTint * (pow(blkL, 1.85) * 1.35) * (todWeight * scale);
            outRgb += litPool;
        }
    }

    // Soft DL1..DL3 distant town glow at night via 4-tap blurred g_ColorClipmap emissive hints (0 extra VRAM)
    if (dimId == 0u && !isWater && !isEmissive && nightFactor > 0.20 && dist > 190.0 && glowBoost) {
        float clipSize = max(g_ClipmapParams.x, 64.0);
        float2 cuv = (i.worldPos.xz - g_ShadowParams.zw) / clipSize;
        if (cuv.x > 0.01 && cuv.x < 0.99 && cuv.y > 0.01 && cuv.y < 0.99) {
            uint cwT = 512u, chT = 512u;
            g_ColorClipmap.GetDimensions(cwT, chT);
            const float stepUv = 1.5 * rcp(max(float(cwT), 256.0));
            static const float2 kTownOff[4] = {
                float2(-stepUv, 0.0), float2(stepUv, 0.0), float2(0.0, -stepUv), float2(0.0, stepUv)
            };
            float townHit = 0.0;
            [unroll] for (uint ti = 0u; ti < 4u; ++ti) {
                float4 ct = g_ColorClipmap.SampleLevel(g_LinearClp, cuv + kTownOff[ti], 0);
                if (ct.a > 0.68 && ct.a < 0.82) townHit += 0.25;
            }
            if (townHit > 0.01) {
                float distW = smoothstep(190.0, 320.0, dist) * (1.0 - smoothstep(1400.0, 2400.0, dist));
                outRgb += surfAlb * float3(1.00, 0.74, 0.34) * (townHit * nightFactor * distW * 0.22 * scale);
            }
        }
    }

    // Pack per-pixel material tag in alpha (0.5=water, 1.0=solid, 1.15=blocklit pool -> guard split-toning, 1.5=direct emissive -> retain bloom & exempt split-toning)
    float alphaTag = isEmissive ? 1.5 : (isWater ? 0.5 : ((blkL > 0.14) ? 1.15 : 1.0));
    o.color = float4(max(outRgb, 0.0), alphaTag);
    return o;
}
