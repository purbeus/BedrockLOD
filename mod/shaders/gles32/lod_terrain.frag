#version 320 es
precision highp float;
precision highp int;
precision highp sampler2D;
precision highp sampler2DShadow;
precision highp usampler2D;

// BedrockLOD GLSL ES 3.20 Terrain, Water, Shadow & Fog Fragment Shader
// Mirrors lod_terrain.hlsl shading, 2-tier shadows, water reflections, emissives & chunk masking.

const uint LOD_FLAG_DISTANT_SHADOWS    = 1u << 0u;
const uint LOD_FLAG_VIBRANTPT_SCALE    = 1u << 1u;

const uint LOD_VFLAG_WATER_RIPPLES     = 1u << 0u;
const uint LOD_VFLAG_WATER_ABSORPTION  = 1u << 1u;
const uint LOD_VFLAG_PROC_FLORA        = 1u << 2u;
const uint LOD_VFLAG_MICRO_DETAIL      = 1u << 3u;
const uint LOD_VFLAG_EMISSIVE_GLOW     = 1u << 4u;
const uint LOD_VFLAG_CLOUD_SHADOWS     = 1u << 5u;
const uint LOD_VFLAG_DITHER_TRACER     = 1u << 7u;
const uint LOD_VFLAG_WATER_REFLECTIONS = 1u << 8u;

const uint SPAN_FLAG_SOLID             = 1u << 0u;
const uint SPAN_FLAG_WATER             = 1u << 1u;
const uint SPAN_FLAG_FOLIAGE           = 1u << 2u;
const uint SPAN_FLAG_EMISSIVE          = 1u << 3u;
const uint SPAN_FLAG_COOL_LIGHT        = 1u << 4u;

layout(std140, binding = 0) uniform LodFrameCB {
    mat4  g_ViewProj;
    mat4  g_SunViewProj;
    vec4  g_CamPos;
    vec4  g_SunDir;
    vec4  g_SunRadiance;
    vec4  g_SkyZenith;
    vec4  g_SkyHorizon;
    vec4  g_ShadowParams;
    vec4  g_ClipmapParams;
    uvec4 g_FlagsAndDim;
    vec4  g_CloudParams;
    vec4  g_VisualParamsA;
    uvec4 g_VisualFlags;
    vec4  g_ShadowOrigin;
    ivec4 g_NativeMaskParams;
    vec4  g_InteropScaleParams;
};

layout(binding = 0) uniform sampler2DShadow u_ShadowMap;
layout(binding = 1) uniform sampler2D       u_HeightClipmap;
layout(binding = 2) uniform sampler2D       u_ColorClipmap;
layout(binding = 3) uniform usampler2D      u_NativeChunkMask;

layout(location = 0) in vec3 v_WorldPos;
layout(location = 1) in vec3 v_Normal;
layout(location = 2) in vec3 v_Albedo;
layout(location = 3) in vec4 v_LightData;
layout(location = 4) flat in uint v_QuadMeta;

layout(location = 0) out vec4  outColor;
layout(location = 1) out float outLinearDepth;

float saturate(float x) { return clamp(x, 0.0, 1.0); }
vec3  saturate3(vec3 x) { return clamp(x, vec3(0.0), vec3(1.0)); }

float LodHash2(vec2 cell) {
    ivec2 ic = ivec2(floor(cell));
    uint  h  = uint(ic.x * 374761393) ^ uint(ic.y * 668265263) ^ 0x9E3779B9u;
    h        = (h ^ (h >> 13u)) * 1274126177u;
    return float((h ^ (h >> 16u)) & 0xFFFFu) * (1.0 / 65535.0);
}

float LodValueNoise2D(vec2 p) {
    vec2 i = floor(p);
    vec2 f = p - i;
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    return mix(
        mix(LodHash2(i), LodHash2(i + vec2(1.0, 0.0)), u.x),
        mix(LodHash2(i + vec2(0.0, 1.0)), LodHash2(i + vec2(1.0, 1.0)), u.x),
        u.y
    );
}

vec2 EvalOrganicWaveGrad(vec2 p, float eps) {
    float hC = LodValueNoise2D(p);
    float hX = LodValueNoise2D(p + vec2(eps, 0.0));
    float hZ = LodValueNoise2D(p + vec2(0.0, eps));
    return vec2(hX - hC, hZ - hC) / eps;
}

float EvaluateLodCloudShadow(vec3 worldPos, vec3 sunDir, float distToCam) {
    if ((g_VisualFlags.x & LOD_VFLAG_CLOUD_SHADOWS) == 0u || g_VisualParamsA.y <= 0.005) return 1.0;
    float mistFade = 1.0 - smoothstep(260.0, 960.0, distToCam);
    if (mistFade <= 0.005) return 1.0;
    float sunY     = max(sunDir.y, 0.22);
    float cloudAlt = (g_InteropScaleParams.w > 64.0) ? g_InteropScaleParams.w : 192.0;
    float alt      = max(cloudAlt - worldPos.y, 8.0);
    vec2  projXZ   = worldPos.xz + sunDir.xz * (alt / sunY) + g_CloudParams.xy;
    vec2  fp       = projXZ * (0.10 * max(g_CloudParams.z, 0.25));
    vec2  cp       = fp * 0.5;
    float front    = LodValueNoise2D(cp * 0.026 + vec2(7.3, -11.4));
    float coreD    = LodValueNoise2D(cp * 0.11);
    float rimD     = LodValueNoise2D(fp * 0.21 + vec2(19.3, 7.1));
    float dens     = coreD * 0.78 + rimD * 0.22 + (front - 0.50) * 0.18;
    float thBase   = mix(0.74, 0.34, saturate(g_CloudParams.w));
    float thr      = mix(thBase, min(thBase, 0.43), saturate(g_SkyZenith.w));
    float occ      = smoothstep(thr - 0.05, thr + 0.11, dens);
    return 1.0 - occ * saturate(g_VisualParamsA.y) * mistFade * 0.58;
}

// Tier-1: 4-tap rotated PCF on texel-snapped orthographic sun shadow map (D16)
float SampleTier1Shadow(vec3 worldPos, vec3 N, vec3 L) {
    float ndotl     = max(dot(N, L), 0.0);
    vec3  biasedRel = (worldPos + N * (0.35 + 1.15 * (1.0 - ndotl))) - g_ShadowOrigin.xyz;
    vec4  sc        = g_SunViewProj * vec4(biasedRel, 1.0);
    vec3  ndc       = sc.xyz / max(abs(sc.w), 1e-5);
    vec2  uv        = ndc.xy * 0.5 + 0.5;
    float z         = ndc.z  * 0.5 + 0.5;
    if (uv.x <= 0.002 || uv.x >= 0.998 || uv.y <= 0.002 || uv.y >= 0.998 || z <= 0.0 || z >= 1.0) {
        return 1.0;
    }

    float bias = 0.00045 + 0.0014 * (1.0 - ndotl);
    float cmpZ = saturate(z - bias);
    float tex  = g_ShadowParams.y;

    const vec2 kOffsets[4] = vec2[4](
        vec2(-0.70, -0.35), vec2( 0.70,  0.35),
        vec2(-0.35,  0.70), vec2( 0.35, -0.70)
    );
    float sum = 0.0;
    for (int i = 0; i < 4; ++i) {
        sum += texture(u_ShadowMap, vec3(uv + kOffsets[i] * tex, cmpZ));
    }
    return sum * 0.25;
}

// Tier-2: Horizon-wide 4-step heightfield raymarch against camera-centered 512^2 height clipmap
float SampleTier2HeightfieldShadow(vec3 worldPos, vec3 L) {
    float clipSize = max(g_ClipmapParams.x, 64.0);
    vec2  sunXZ    = L.xz;
    float xzLen    = length(sunXZ);
    if (xzLen < 1e-3 || L.y <= 0.04) return 0.35;
    vec2 stepDir = sunXZ / xzLen;

    const float kDists[4] = float[4](18.0, 48.0, 112.0, 220.0);
    float vis = 1.0;
    for (int i = 0; i < 4; ++i) {
        float d        = kDists[i];
        vec2  sampleXZ = worldPos.xz + stepDir * d;
        vec2  uv       = (sampleXZ - g_ShadowParams.zw) / clipSize;
        if (uv.x > 0.01 && uv.x < 0.99 && uv.y > 0.01 && uv.y < 0.99) {
            float mapH = textureLod(u_HeightClipmap, uv, 0.0).r * 1023.0 - 64.0;
            float rayH = worldPos.y + d * (L.y / xzLen) + 2.5;
            if (mapH > rayH) {
                float pen = saturate((mapH - rayH) * 0.14);
                vis = min(vis, 1.0 - pen * 0.85);
            }
        }
    }
    return vis;
}

vec3 EvaluateLodWaterSkyRefl(vec3 R, vec3 sunDir, float sunEl, float rain) {
    vec3  d       = normalize(R);
    float up      = saturate(d.y);
    float cosSun  = dot(d, sunDir);
    float VdotSM1 = saturate(cosSun); VdotSM1 *= VdotSM1;
    float VdotSM2 = VdotSM1 * VdotSM1;

    float dayT     = smoothstep(-0.04, 0.34, sunEl);
    float noonT    = smoothstep(0.14, 0.62, sunEl);
    float invNoon  = 1.0 - noonT;
    float nightF   = saturate((-sunEl - 0.02) / 0.14);
    float twilight = saturate(1.0 - abs(sunEl - 0.03) / 0.20) * smoothstep(-0.15, -0.02, sunEl) * (1.0 - 0.60 * rain);
    float sw       = 1.60;

    vec3  dayZen  = max(g_SkyZenith.rgb, vec3(0.02, 0.04, 0.08)) * vec3(0.92, 1.02, 1.18);
    vec3  dayHor  = mix(
        max(g_SkyHorizon.rgb, vec3(0.02, 0.03, 0.05)) * vec3(1.08, 1.04, 1.06),
        vec3(1.38, 0.86, 0.50) * sw,
        invNoon * (0.45 + 0.35 * VdotSM1) * (1.0 - 0.70 * rain)
    );
    vec3  dayMid  = mix(dayZen * 1.18, dayHor * 0.98, 0.52);
    float vGrad   = pow(max(1.0 - up, 0.0), 1.85);
    float hGrad   = pow(max(1.0 - up, 0.0), 3.4);
    vec3  daySky  = mix(mix(dayZen, dayMid, vGrad), dayHor, hGrad);

    vec3  twiZen  = vec3(0.036, 0.044, 0.235);
    vec3  twiMid  = vec3(0.340, 0.190, 0.285);
    vec3  twiHor  = vec3(1.120, 0.500, 0.215) * sw;
    vec3  twiSun  = vec3(1.480, 0.680, 0.220) * sw;
    float twiUp1  = pow(max(1.0 - up, 0.0), 1.55);
    float twiUp2  = pow(max(1.0 - up, 0.0), 3.2);
    vec3  twiSky  = mix(mix(twiZen, twiMid, twiUp1), twiHor, twiUp2);
    twiSky        = mix(twiSky, twiSun, twiUp2 * VdotSM1 * 0.72);
    float twiPk   = max(twiSky.r, max(twiSky.g, twiSky.b));
    if (twiPk > 1.10) {
        float tL = dot(twiSky, vec3(0.2126, 0.7152, 0.0722));
        twiSky   = mix(twiSky, vec3(tL * 1.18, tL * 0.88, tL * 0.68), saturate((twiPk - 1.10) * 0.35));
    }

    vec3  nightZen = vec3(0.0009, 0.0026, 0.0068);
    vec3  nightMid = vec3(0.0032, 0.0080, 0.0158);
    vec3  nightHor = vec3(0.0095, 0.0185, 0.0305);
    float nUp1     = pow(max(1.0 - up, 0.0), 1.45);
    float nUp2     = pow(max(1.0 - up, 0.0), 2.80);
    vec3  nightSky = mix(mix(nightZen, nightMid, nUp1), nightHor, nUp2);

    vec3  skyCol   = mix(mix(daySky, nightSky, nightF), twiSky, twilight * 0.92);
    skyCol        += dayMid * (VdotSM2 * 0.16 * dayT * (1.0 - rain));

    float glareCos = saturate(cosSun);
    float g2 = glareCos * glareCos;
    float g4 = g2 * g2;
    float g8 = g4 * g4;
    float glare    = (0.075 / (1.0 - 0.925 * g8) - 0.075) * (1.0 - 0.55 * rain);
    vec3  glareCol = mix(vec3(0.38, 0.50, 0.66), vec3(1.15, 0.88, 0.62) * sw, dayT);
    skyCol        += glareCol * (glare * mix(0.28, 0.55, dayT) * (0.55 + 0.45 * hGrad));

    float sLuma    = dot(skyCol, vec3(0.2126, 0.7152, 0.0722));
    skyCol         = mix(skyCol, vec3(sLuma * 0.92, sLuma * 0.97, sLuma * 1.06), 0.55 * rain) * (1.0 - 0.35 * rain);
    return max(skyCol, vec3(0.0));
}

vec3 ApplyLodCloudReflection(
    vec3  originW,
    vec3  reflDir,
    vec3  skyRefl,
    float dayFactor,
    float twilightW,
    float rain,
    vec3  sunRad,
    vec3  skyBase
) {
    if (reflDir.y <= 0.025) return skyRefl;
    float cloudAlt = (g_InteropScaleParams.w > 64.0) ? g_InteropScaleParams.w : 192.0;
    float alt      = max(cloudAlt - originW.y, 12.0);
    float tC       = alt / reflDir.y;
    if (tC > 2600.0) return skyRefl;

    vec2  projXZ = originW.xz + reflDir.xz * tC + g_CloudParams.xy;
    vec2  gridP  = projXZ * (0.10 * max(g_CloudParams.z, 0.25));
    vec2  fineC  = floor(gridP) + 0.5;
    vec2  crseC  = floor(gridP * 0.5) + 0.5;

    float front  = LodValueNoise2D(crseC * 0.026 + vec2(7.3, -11.4));
    float coreD  = LodValueNoise2D(crseC * 0.11);
    float rimD   = LodValueNoise2D(fineC * 0.21 + vec2(19.3, 7.1));
    float dens   = coreD * 0.78 + rimD * 0.22 + (front - 0.50) * 0.18;
    float thBase = mix(0.74, 0.34, saturate(g_CloudParams.w));
    float thr    = mix(thBase, min(thBase, 0.43), rain);

    float edgeSoft = mix(0.018, 0.075, smoothstep(260.0, 1400.0, tC));
    float cAlpha   = smoothstep(thr - edgeSoft, thr + edgeSoft, dens) * (1.0 - smoothstep(1150.0, 2450.0, tC));
    if (cAlpha <= 0.01) return skyRefl;

    float sunCore    = saturate((dens - thr) * 3.2);
    vec3  dayCloud   = mix(
        skyBase * 0.96 + vec3(0.14, 0.16, 0.20),
        vec3(0.95, 0.97, 1.00) + sunRad * 0.28,
        0.54 + 0.26 * sunCore
    ) * (1.0 - 0.40 * rain);
    vec3  twiCloud   = mix(vec3(0.42, 0.26, 0.34), vec3(1.18, 0.64, 0.42), 0.35 + 0.45 * sunCore) * (1.0 - 0.45 * rain);
    vec3  nightCloud = vec3(0.010, 0.015, 0.028) * (1.0 - 0.35 * rain);
    vec3  litCloud   = mix(dayCloud, twiCloud, twilightW * 0.85);
    vec3  cloudCol   = mix(nightCloud, litCloud, max(dayFactor, twilightW * 0.65));
    float angleFade  = mix(0.55, 0.88, smoothstep(0.03, 0.28, reflDir.y));
    return mix(skyRefl, cloudCol, cAlpha * angleFade);
}

// Mobile-tuned world-space heightfield reflection (12 coarse steps + 2 binary refine steps)
bool TraceLodWaterHeightfieldRefl(
    vec3      originW,
    vec3      reflDir,
    vec3      sunDir,
    float     dayFactor,
    float     nightFactor,
    float     rain,
    vec3      sunRad,
    vec3      effSkyBase,
    vec3      skyReflCol,
    float     hdrScale,
    float     reflExp,
    out vec3  outReflCol
) {
    outReflCol = skyReflCol;
    if (reflDir.y <= 0.005) return false;

    ivec2 clipDims = textureSize(u_HeightClipmap, 0);
    float clipDimF = max(float(clipDims.x), 256.0);
    float invDimF  = 1.0 / clipDimF;
    int   clipMaxI = max(clipDims.x - 1, 0);

    float clipSize = max(g_ClipmapParams.x, 64.0);
    float invClip  = 1.0 / clipSize;
    vec3  dir      = normalize(vec3(reflDir.x, max(reflDir.y, 0.010), reflDir.z));

    const float kSteps[12] = float[12](
        4.0, 10.0, 20.0, 36.0, 60.0, 96.0,
        150.0, 230.0, 350.0, 520.0, 780.0, 1180.0
    );
    float tLo = 0.0;
    float tHi = 0.0;
    bool  hit = false;
    for (int si = 0; si < 12; ++si) {
        float t  = kSteps[si];
        vec3  p  = originW + dir * t;
        vec2  uv = (p.xz - g_ShadowParams.zw) * invClip;
        if (uv.x <= 0.01 || uv.x >= 0.99 || uv.y <= 0.01 || uv.y >= 0.99) break;
        float rawH = textureLod(u_HeightClipmap, uv, 0.0).r;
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

    for (int bi = 0; bi < 2; ++bi) {
        float tMid  = 0.5 * (tLo + tHi);
        vec3  pMid  = originW + dir * tMid;
        vec2  uvMid = clamp((pMid.xz - g_ShadowParams.zw) * invClip, vec2(0.002), vec2(0.998));
        float rawM  = textureLod(u_HeightClipmap, uvMid, 0.0).r;
        float mapM  = rawM * 1023.0 - 64.0;
        if (rawM > 1e-4 && mapM >= pMid.y && mapM > originW.y + 0.65) {
            tHi = tMid;
        } else {
            tLo = tMid;
        }
    }

    float tHit    = tHi;
    float cellW   = max(clipSize * invDimF, 1.0);
    vec2  dirXZ   = dir.xz / max(length(dir.xz), 1e-3);
    vec3  hitW    = originW + dir * tHit;
    vec2  hitUv   = (hitW.xz + dirXZ * (cellW * 0.45) - g_ShadowParams.zw) * invClip;
    if (hitUv.x <= 0.01 || hitUv.x >= 0.99 || hitUv.y <= 0.01 || hitUv.y >= 0.99) return false;

    ivec2 texPx = clamp(ivec2(floor(hitUv * clipDimF)), ivec2(0), ivec2(clipMaxI));
    vec4  ctPt  = texelFetch(u_ColorClipmap, texPx, 0);
    if (ctPt.a < 0.05 || ctPt.a > 0.90) return false;

    vec4  ctLin     = textureLod(u_ColorClipmap, hitUv, 0.0);
    vec3  hitAlbRgb = (ctLin.a > 0.85 || ctLin.a < 0.15) ? ctPt.rgb : ctLin.rgb;

    float hC     = textureLod(u_HeightClipmap, hitUv, 0.0).r * 1023.0 - 64.0;
    float hR     = textureLod(u_HeightClipmap, clamp(hitUv + vec2(invDimF, 0.0), vec2(0.002), vec2(0.998)), 0.0).r * 1023.0 - 64.0;
    float hD     = textureLod(u_HeightClipmap, clamp(hitUv + vec2(0.0, invDimF), vec2(0.002), vec2(0.998)), 0.0).r * 1023.0 - 64.0;
    vec3  hN     = normalize(vec3(hC - hR, max(cellW * 0.85, 2.0), hC - hD));
    float hNdotL = max(dot(hN, sunDir), 0.0);
    float hFace  = mix(0.76, 1.00, saturate(hN.y));
    vec3  albLin = saturate3(hitAlbRgb) * saturate3(hitAlbRgb);

    float terrReflScale = mix(hdrScale, max(hdrScale * 1.40, reflExp * 0.62), dayFactor);
    vec3  hLit = albLin * (
        sunRad * (hNdotL * 0.94 * dayFactor) +
        effSkyBase * (hFace * mix(0.20, 0.64, dayFactor)) +
        vec3(0.008, 0.013, 0.022) * (nightFactor * 0.60)
    ) * terrReflScale;
    if (ctPt.a > 0.68 && ctPt.a < 0.82) {
        hLit += albLin * vec3(1.00, 0.72, 0.36) * mix(0.85, 1.85, nightFactor) * hdrScale;
    }

    float aerialT   = saturate(1.0 - exp(-max(tHit - 96.0, 0.0) * 0.00085));
    float grazeFade = smoothstep(0.006, 0.055, reflDir.y);
    float distFade  = 1.0 - smoothstep(950.0, 1520.0, tHit);
    vec3  foggedHit = mix(hLit, skyReflCol, aerialT * 0.68);
    outReflCol      = mix(skyReflCol, foggedHit, distFade * grazeFade * 0.95);
    return true;
}

void main() {
    vec3 N = normalize(v_Normal);

    // Exact per-chunk / per-subchunk live native chunk mask before depth write
    if (g_NativeMaskParams.w != 0) {
        vec3  maskWorld = v_WorldPos - N * 0.05;
        ivec2 chunkXZ   = ivec2(floor(maskWorld.xz * (1.0 / 16.0)));
        ivec2 maskUv    = chunkXZ - g_NativeMaskParams.xy;
        if (maskUv.x >= 0 && maskUv.x < g_NativeMaskParams.z &&
            maskUv.y >= 0 && maskUv.y < g_NativeMaskParams.z) {
            uint cMask = texelFetch(u_NativeChunkMask, maskUv, 0).r;
            if ((cMask & 0x80000000u) != 0u) {
                discard;
            } else if (cMask != 0u) {
                int subY = clamp(int(floor(maskWorld.y * (1.0 / 16.0))) + 4, 0, 23);
                if ((cMask & (1u << uint(subY))) != 0u) {
                    discard;
                }
            }
        }
    }

    vec3  relPos  = v_WorldPos - g_CamPos.xyz;
    float dist    = length(relPos);
    outLinearDepth = dist;

    vec3  V          = -relPos / max(dist, 1e-4);
    float sunLen     = length(g_SunDir.xyz);
    vec3  L          = (sunLen > 1e-4) ? (g_SunDir.xyz / sunLen) : vec3(0.35, 0.85, 0.38);
    uint  dimId      = g_FlagsAndDim.y;
    uint  flags      = uint(floor(v_LightData.w + 0.5));
    uint  vFlags     = g_VisualFlags.x;
    bool  isWater    = (flags & SPAN_FLAG_WATER) != 0u;
    bool  isFoliage  = (flags & SPAN_FLAG_FOLIAGE) != 0u;
    bool  isEmissive = (flags & SPAN_FLAG_EMISSIVE) != 0u;
    bool  isCoolEmit = (flags & SPAN_FLAG_COOL_LIGHT) != 0u;
    bool  isDither   = (vFlags & LOD_VFLAG_DITHER_TRACER) != 0u;

    vec3 surfAlb = v_Albedo;
    if (dimId == 0u && !isWater && !isEmissive) {
        bool isGrassSurf = ((v_QuadMeta == 1u || v_QuadMeta == 2u) && N.y > 0.5 && !isFoliage);
        if (isGrassSurf && g_VisualFlags.y != 0u) {
            uint pG  = g_VisualFlags.y;
            vec3 shG = clamp(vec3(float((pG >> 16u) & 255u), float((pG >> 8u) & 255u), float(pG & 255u)) * (1.0 / 200.0) + 0.5, vec3(0.65), vec3(1.30));
            surfAlb  = clamp(surfAlb * (shG * shG), vec3(0.0), vec3(1.0));
        } else if (isFoliage && g_VisualFlags.z != 0u) {
            uint pF  = g_VisualFlags.z;
            vec3 shF = clamp(vec3(float((pF >> 16u) & 255u), float((pF >> 8u) & 255u), float(pF & 255u)) * (1.0 / 200.0) + 0.5, vec3(0.65), vec3(1.25));
            surfAlb  = clamp(surfAlb * mix(vec3(1.0), shF * shF, 0.75), vec3(0.0), vec3(1.0));
        }
    }

    float detailFade = 1.0 - smoothstep(180.0, 650.0, dist);
    vec3  sampleW    = isDither ? (floor(v_WorldPos * 16.0) * (1.0 / 16.0)) : v_WorldPos;
    float velvetRim  = 0.0;

    if (!isWater && !isEmissive && detailFade > 0.01) {
        bool isGrassTop = (dimId == 0u && v_QuadMeta == 2u && N.y > 0.5 && !isFoliage);

        if ((vFlags & LOD_VFLAG_PROC_FLORA) != 0u && isGrassTop) {
            float floraFade   = 1.0 - smoothstep(100.0, 520.0, dist);
            float stippleFade = 1.0 - smoothstep(110.0, 420.0, dist);
            vec2  gCell       = floor(sampleW.xz * 2.0);
            float tuftN       = LodHash2(gCell);
            float macro       = LodValueNoise2D(sampleW.xz * 0.16);
            surfAlb          *= mix(1.0, (0.85 + 0.28 * tuftN) * (0.90 + 0.20 * macro), max(detailFade, floraFade));
            float bladeHash   = LodHash2(gCell + vec2(37.1, -91.3));
            float bladeMask   = step(0.62, bladeHash) * stippleFade;
            surfAlb           = mix(surfAlb, surfAlb * vec3(0.84, 0.91, 0.82), bladeMask * 0.22);
            velvetRim         = pow(1.0 - saturate(dot(N, V)), 2.8) * saturate(dot(-V, L) * 0.5 + 0.5) * max(detailFade, floraFade) * 0.34;
        }

        if ((vFlags & LOD_VFLAG_MICRO_DETAIL) != 0u) {
            if (isFoliage) {
                float dap = LodValueNoise2D(sampleW.xz * 0.55 + sampleW.yy * 0.35);
                surfAlb  *= mix(1.0, 0.84 + 0.30 * dap, detailFade);
            } else if (abs(N.y) < 0.5) {
                float strata = sin(sampleW.y * 1.45 + LodValueNoise2D(sampleW.xz * 0.08) * 3.0) * 0.5 + 0.5;
                float grain  = LodValueNoise2D(vec2(sampleW.x + sampleW.z, sampleW.y) * 0.75);
                surfAlb     *= mix(1.0, 0.88 + 0.18 * strata + 0.08 * (grain - 0.5), detailFade);
            }
        }
    }

    float faceShade = (N.y > 0.5) ? 1.00 : ((N.y < -0.5) ? 0.68 : ((abs(N.x) > 0.5) ? 0.86 : 0.78));
    float skyL      = v_LightData.x;
    float blkL      = v_LightData.y;
    float ao        = mix(0.58, 1.00, v_LightData.z);
    if (isFoliage) {
        ao *= (N.y > 0.5) ? 0.92 : ((N.y < -0.5) ? 0.58 : 0.70);
    }
    float ndotl = max(dot(N, L), 0.0);

    float shadowVis = 1.0;
    if ((g_FlagsAndDim.x & LOD_FLAG_DISTANT_SHADOWS) != 0u) {
        if (dimId == 0u) {
            float rShad   = max(g_ShadowParams.x, 128.0);
            float t1      = (dist < rShad) ? SampleTier1Shadow(v_WorldPos, N, L) : 1.0;
            float t2      = SampleTier2HeightfieldShadow(v_WorldPos, L);
            float blendT2 = smoothstep(rShad * 0.75, rShad * 0.98, dist);
            float rawVis  = mix(min(t1, mix(1.0, t2, 0.45)), t2, blendT2);
            shadowVis     = mix(1.0, rawVis, g_SunRadiance.w);
        } else if (dimId == 2u) {
            shadowVis = mix(1.0, SampleTier2HeightfieldShadow(v_WorldPos, normalize(vec3(0.45, 0.75, 0.48))), 0.65);
        } else {
            shadowVis = mix(0.55, 1.0, ao);
        }
    }

    bool  isInterop   = (g_FlagsAndDim.x & LOD_FLAG_VIBRANTPT_SCALE) != 0u;
    float scale       = (g_InteropScaleParams.x > 0.001) ? g_InteropScaleParams.x : ((g_CamPos.w > 0.001) ? g_CamPos.w : 0.25);
    float nightScale  = (g_InteropScaleParams.y > 0.001) ? g_InteropScaleParams.y : scale;
    float rain        = saturate(g_SkyZenith.w);
    float sunEl       = g_SunDir.w;
    float dayFactor   = smoothstep(-0.08, 0.18, sunEl);
    float nightFactor = 1.0 - dayFactor;
    float cloudShadow = (dimId == 0u && dayFactor > 0.01) ? EvaluateLodCloudShadow(v_WorldPos, L, dist) : 1.0;
    float effSunVis   = shadowVis * cloudShadow;

    vec3 outRgb = vec3(0.0);
    if (dimId == 0u) {
        vec3  sunRad     = max(g_SunRadiance.rgb, vec3(0.0)) * (1.0 - 0.72 * rain);
        vec3  skyBase    = max(mix(g_SkyHorizon.rgb, g_SkyZenith.rgb, 0.42), vec3(0.0));
        float skyLuma    = dot(skyBase, vec3(0.2126, 0.7152, 0.0722));
        vec3  overcast   = mix(skyBase, vec3(skyLuma * 0.90, skyLuma * 0.95, skyLuma * 1.04), 0.55 * rain) * (1.0 - 0.32 * rain);
        vec3  nightSkyC  = vec3(0.006, 0.011, 0.020) * (1.0 - 0.35 * rain);
        vec3  effSkyBase = mix(min(overcast, nightSkyC * 2.2), overcast, dayFactor);
        vec3  effZenith  = mix(nightSkyC * 1.6, max(g_SkyZenith.rgb, vec3(0.06, 0.14, 0.30)) * (1.0 - 0.35 * rain), dayFactor);

        float inShadW    = 1.0 - saturate(ndotl * effSunVis * dayFactor * 2.4);
        vec3  warmBounce = vec3(1.06, 1.02, 0.92) * ((isFoliage ? 0.14 : 0.19) * dayFactor * (1.0 - 0.75 * rain) * mix(0.55, 1.0, cloudShadow) * (1.0 - inShadW * (isFoliage ? 0.72 : 0.30)));
        vec3  shadowSky  = mix(effSkyBase, effZenith, inShadW * (isFoliage ? 0.72 : 0.28) * dayFactor * (1.0 - 0.55 * rain));
        vec3  skyAmb     = shadowSky * (0.26 + 0.74 * skyL) + sunRad * warmBounce;

        vec3  moonDir    = (sunEl < 0.0 && L.y > 0.05) ? L : normalize(vec3(-L.x, max(-L.y, 0.18), -L.z));
        float moonNdotL  = max(dot(N, moonDir), 0.0);
        vec3  moonRad    = max(g_SunRadiance.rgb * (1.0 - 0.68 * rain), vec3(0.022, 0.032, 0.048));
        float folSss     = isFoliage ? (max(-dot(N, L), 0.0) * 0.24 * effSunVis * dayFactor) : 0.0;
        float sunGain    = isFoliage ? 1.10 : 1.34;
        vec3  directSun  = surfAlb * sunRad * ((ndotl + velvetRim + folSss) * effSunVis * sunGain * dayFactor);
        vec3  directMoon = surfAlb * moonRad * (moonNdotL * (0.45 + 0.55 * skyL) * faceShade * ao * nightFactor * 0.72);

        float sPeak      = max(sunRad.r, max(sunRad.g, sunRad.b));
        vec3  sNorm      = (sPeak > 1e-4) ? (sunRad / sPeak) : vec3(1.0, 0.95, 0.85);
        vec3  compT      = clamp(vec3(1.22, 1.16, 1.28) - sNorm * vec3(0.50, 0.24, 0.12), vec3(0.62), vec3(1.38));
        vec3  blueShad   = isDither ? (compT * vec3(0.76, 0.92, 1.28)) : (compT * vec3(0.86, 0.95, 1.16));
        float shadTintW  = inShadW * (isFoliage ? 0.80 : 0.30) * (1.0 - 0.45 * rain) * dayFactor;
        float dayAmbGain = isFoliage ? mix(0.56, 0.36, inShadW) : mix(0.66, 0.54, inShadW);
        vec3  dayAmb     = surfAlb * skyAmb * mix(vec3(1.0), blueShad, shadTintW) * (faceShade * ao * dayAmbGain * dayFactor);
        vec3  nightHemi  = (vec3(0.0052, 0.0102, 0.0175) * (0.30 + 0.70 * skyL) + vec3(0.0042, 0.0056, 0.0064)) * (1.0 - 0.32 * rain);
        vec3  nightAmb   = surfAlb * nightHemi * (faceShade * ao * (isFoliage ? 0.78 : 1.00) * nightFactor);

        if (!isFoliage && dayFactor > 0.05) {
            float termW = smoothstep(0.0, 0.26, ndotl) * (1.0 - smoothstep(0.14, 0.42, ndotl)) * effSunVis * dayFactor;
            directSun  *= mix(vec3(1.0), vec3(1.08, 0.98, 0.90), termW * 0.45);
        }
        outRgb = (directSun + dayAmb) * scale + (directMoon + nightAmb) * nightScale;

        if (isWater) {
            vec3 wN = N;
            if ((vFlags & LOD_VFLAG_WATER_RIPPLES) != 0u && N.y > 0.5) {
                vec2  ddxXZ  = dFdx(v_WorldPos.xz);
                vec2  ddyXZ  = dFdy(v_WorldPos.xz);
                float pxFoot = max(max(length(ddxXZ), length(ddyXZ)), 0.02);
                float swAtt  = exp(-pow(pxFoot * 0.22, 2.0)) * (1.0 - smoothstep(280.0, 820.0, dist));
                float o1Att  = exp(-pow(pxFoot * 0.78, 2.0)) * (1.0 - smoothstep(120.0, 340.0, dist));
                float o2Att  = exp(-pow(pxFoot * 1.65, 2.0)) * (1.0 - smoothstep(64.0,  175.0, dist));
                if (swAtt > 0.005 || o1Att > 0.005 || o2Att > 0.005) {
                    vec2  wCoord = (isDither && dist < 96.0) ? sampleW.xz : v_WorldPos.xz;
                    vec2  wt     = wCoord - floor(wCoord * (1.0 / 256.0)) * 256.0;
                    float tW     = g_VisualParamsA.x * 1.15;
                    vec2  grad   = vec2(0.0);
                    if (swAtt > 0.005) {
                        vec2 p0 = vec2(wt.x * 0.145 + wt.y * 0.085, -wt.x * 0.085 + wt.y * 0.145) + vec2(tW * 0.22, -tW * 0.16);
                        vec2 g0 = EvalOrganicWaveGrad(p0, 0.12);
                        grad   += vec2(g0.x * 0.86 - g0.y * 0.51, g0.x * 0.51 + g0.y * 0.86) * (0.48 * swAtt);
                    }
                    if (o1Att > 0.005) {
                        vec2 p1 = vec2(wt.x * 0.42 - wt.y * 0.26, wt.x * 0.26 + wt.y * 0.42) + vec2(-tW * 0.46, tW * 0.34);
                        vec2 g1 = EvalOrganicWaveGrad(p1, 0.14);
                        grad   += vec2(g1.x * 0.85 + g1.y * 0.53, -g1.x * 0.53 + g1.y * 0.85) * (0.64 * o1Att);
                    }
                    if (o2Att > 0.005) {
                        vec2 p2 = vec2(wt.x * 0.72 + wt.y * 0.96, -wt.x * 0.96 + wt.y * 0.72) + vec2(tW * 0.68, tW * 0.52);
                        vec2 g2 = EvalOrganicWaveGrad(p2, 0.16);
                        grad   += vec2(g2.x * 0.60 - g2.y * 0.80, g2.x * 0.80 + g2.y * 0.60) * (0.42 * o2Att);
                    }
                    float amp = 0.044 * (1.0 - 0.35 * rain);
                    wN = normalize(vec3(grad.x * amp, 1.0, grad.y * amp));
                }
            }

            vec3 R = reflect(-V, wN);
            if (R.y < 0.015) {
                R = normalize(vec3(R.x, 0.015, R.z));
            }
            vec3  hvRaw     = L + V;
            float hvLen     = length(hvRaw);
            vec3  H         = (hvLen > 1e-4) ? (hvRaw / hvLen) : wN;
            vec3  hmRaw     = moonDir + V;
            float hmLen     = length(hmRaw);
            vec3  Hmoon     = (hmLen > 1e-4) ? (hmRaw / hmLen) : wN;
            float omvW      = saturate(1.0 - saturate(dot(wN, V)));
            float omvW2     = omvW * omvW;
            float fresnel   = saturate(0.02 + 0.98 * (omvW2 * omvW2 * omvW) + (omvW2 * omvW2) * 0.22);
            float twiWaterW = smoothstep(-0.08, 0.04, sunEl) * (1.0 - smoothstep(0.08, 0.28, sunEl));
            float ndhSun    = max(dot(wN, H), 0.0);
            float sunSpec   = (pow(ndhSun, 132.0) + pow(ndhSun, 22.0) * (0.14 * twiWaterW)) * effSunVis * (1.0 - 0.78 * rain) * dayFactor;
            float moonSpec  = pow(max(dot(wN, Hmoon), 0.0), 48.0) * (1.0 - 0.78 * rain) * nightFactor;

            float waterDepth = max(float(v_QuadMeta) * 0.25, 0.25);
            vec3  biomeWTint = (surfAlb.b >= surfAlb.r * 1.15 && surfAlb.b >= surfAlb.g * 0.85)
                ? clamp(vec3(0.82, 0.96, 1.04) * mix(vec3(1.0), surfAlb / max(surfAlb.b, 0.08), 0.25), vec3(0.65), vec3(1.15))
                : vec3(0.86, 0.98, 1.06);
            vec3  bodyLight  = max((effSkyBase * 0.74 + sunRad * (0.26 * effSunVis * dayFactor)), vec3(0.018, 0.026, 0.036)) * (1.0 - 0.30 * rain);
            vec3  dayDeep    = vec3(0.018, 0.062, 0.088) * biomeWTint * bodyLight * (isInterop ? 0.72 : scale * 2.0);
            vec3  dayShallow = vec3(0.024, 0.095, 0.112) * biomeWTint * bodyLight * (isInterop ? 0.78 : scale * 2.0);
            vec3  nightBody  = vec3(0.0005, 0.0012, 0.0026) * (1.0 - 0.30 * rain);
            vec3  dayBody    = ((vFlags & LOD_VFLAG_WATER_ABSORPTION) != 0u)
                ? mix(dayShallow, dayDeep, saturate(1.0 - exp(-waterDepth * 0.36)))
                : (vec3(0.020, 0.068, 0.092) * biomeWTint * bodyLight * (isInterop ? 0.72 : scale * 2.0));
            vec3  waterBase  = mix(nightBody, dayBody, dayFactor) * mix(1.0, 0.76, twiWaterW);

            if ((vFlags & LOD_VFLAG_WATER_ABSORPTION) != 0u && waterDepth <= 3.5) {
                vec3  bedTint   = vec3(0.24, 0.22, 0.17);
                vec3  bedLight  = (effSkyBase * 0.56 + sunRad * (0.42 * effSunVis * dayFactor)) * mix(0.08, 1.0, dayFactor);
                vec3  bedAbsorb = exp(-waterDepth * vec3(0.42, 0.18, 0.12));
                float shallowW  = smoothstep(3.5, 0.25, waterDepth);
                vec3  bedCol    = bedTint * bedLight * bedAbsorb * scale;
                waterBase       = mix(waterBase, mix(waterBase, bedCol, 0.55), shallowW * (1.0 - 0.35 * rain));
            }

            if ((vFlags & LOD_VFLAG_WATER_ABSORPTION) != 0u && waterDepth <= 1.25 && dist < 440.0) {
                float shoreFade = (1.0 - smoothstep(140.0, 440.0, dist)) * smoothstep(1.30, 0.35, waterDepth);
                float foamN     = LodValueNoise2D(v_WorldPos.xz * 1.25 + vec2(g_VisualParamsA.x * 0.45, -g_VisualParamsA.x * 0.30));
                float foamAmt   = smoothstep(0.56, 0.82, foamN) * shoreFade * 0.36 * mix(0.18, 1.0, dayFactor);
                waterBase       = mix(waterBase, vec3(0.75, 0.84, 0.90) * scale * (0.55 + 0.45 * effSunVis), foamAmt);
            }

            float twilightReflW = saturate(1.0 - abs(sunEl - 0.03) / 0.20) * smoothstep(-0.15, -0.02, sunEl) * (1.0 - 0.60 * rain);
            vec3  skyRefl       = EvaluateLodWaterSkyRefl(R, L, sunEl, rain);
            float reflExp       = (g_InteropScaleParams.z > 0.001) ? g_InteropScaleParams.z : scale;
            vec3  envRefl       = skyRefl * reflExp;
            if ((vFlags & LOD_VFLAG_WATER_REFLECTIONS) != 0u) {
                vec3 skyWithClouds = ApplyLodCloudReflection(v_WorldPos, R, skyRefl, dayFactor, twilightReflW, rain, sunRad, effSkyBase) * reflExp;
                vec3 terrRefl;
                envRefl = TraceLodWaterHeightfieldRefl(v_WorldPos, R, L, dayFactor, nightFactor, rain, sunRad, effSkyBase, skyWithClouds, scale, reflExp, terrRefl)
                    ? terrRefl : skyWithClouds;
            }
            outRgb = mix(waterBase, envRefl, fresnel)
                   + sunRad * (sunSpec * (isInterop ? 1.15 : (0.52 * scale)))
                   + vec3(0.03, 0.05, 0.09) * (moonSpec * 0.26 * scale);
        }
    } else if (dimId == 1u) {
        vec3 netherAmb = vec3(0.28, 0.10, 0.08) * (0.55 + 0.45 * faceShade) * ao;
        outRgb = (surfAlb * netherAmb) * scale;
    } else {
        vec3 endAmb = vec3(0.22, 0.19, 0.28) * (0.50 + 0.50 * faceShade) * ao * shadowVis;
        outRgb = (surfAlb * endAmb) * scale;
    }

    // Distant emissives & 2.5D BFS local light pools
    bool  glowBoost = (vFlags & LOD_VFLAG_EMISSIVE_GLOW) != 0u;
    float headroom  = glowBoost ? mix(1.55, 1.05, dayFactor) : 1.0;
    float todWeight = (dimId == 0u) ? mix(1.0, 0.25, dayFactor) : 1.0;
    if (isEmissive || blkL > 0.01) {
        vec3 emitTint = isCoolEmit ? vec3(0.45, 0.88, 1.00) : vec3(1.00, 0.74, 0.30);
        if (isEmissive) {
            vec3  directCol = mix(surfAlb, emitTint, 0.62);
            float directMul = (dimId == 0u) ? mix(2.25, 1.55, dayFactor) : 2.20;
            outRgb += directCol * (directMul * headroom * scale);
        } else {
            vec3 poolAlbedo = max(surfAlb, vec3(0.05, 0.05, 0.04));
            vec3 litPool    = poolAlbedo * emitTint * (pow(blkL, 1.85) * 1.35) * (todWeight * scale);
            outRgb += litPool;
        }
    }

    // Soft DL1..DL3 distant town glow at night via 4-tap color clipmap hints
    if (dimId == 0u && !isWater && !isEmissive && nightFactor > 0.20 && dist > 190.0 && glowBoost) {
        float clipSize = max(g_ClipmapParams.x, 64.0);
        vec2  cuv      = (v_WorldPos.xz - g_ShadowParams.zw) / clipSize;
        if (cuv.x > 0.01 && cuv.x < 0.99 && cuv.y > 0.01 && cuv.y < 0.99) {
            ivec2 cDims  = textureSize(u_ColorClipmap, 0);
            float stepUv = 1.5 / max(float(cDims.x), 256.0);
            const vec2 kTownOff[4] = vec2[4](
                vec2(-1.0, 0.0), vec2(1.0, 0.0), vec2(0.0, -1.0), vec2(0.0, 1.0)
            );
            float townHit = 0.0;
            for (int ti = 0; ti < 4; ++ti) {
                vec4 ct = textureLod(u_ColorClipmap, cuv + kTownOff[ti] * stepUv, 0.0);
                if (ct.a > 0.68 && ct.a < 0.82) townHit += 0.25;
            }
            if (townHit > 0.01) {
                float distW = smoothstep(190.0, 320.0, dist) * (1.0 - smoothstep(1400.0, 2400.0, dist));
                outRgb += surfAlb * vec3(1.00, 0.74, 0.34) * (townHit * nightFactor * distW * 0.22 * scale);
            }
        }
    }

    // Horizon distance aerial fog for standalone Simple-mode parity
    float fadeStart = max(g_ClipmapParams.y, 48.0);
    float maxLod    = max(g_ClipmapParams.w, fadeStart + 128.0);
    float aerialFog = smoothstep(maxLod * 0.72, maxLod, dist);
    vec3  horColor  = mix(vec3(0.008, 0.014, 0.024), max(g_SkyHorizon.rgb, vec3(0.02)), dayFactor) * scale;
    outRgb          = mix(outRgb, horColor, aerialFog * 0.85);

    float alphaTag = isEmissive ? 1.5 : (isWater ? 0.5 : ((blkL > 0.14) ? 1.15 : 1.0));
    outColor = vec4(max(outRgb, vec3(0.0)), alphaTag);
}
