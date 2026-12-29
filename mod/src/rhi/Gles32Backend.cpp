#include "rhi/Gles32Backend.h"

#include "core/Logger.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace bedrocklod::rhi {
namespace {

// ============================================================================
// Khronos OpenGL ES 3.2 & EGL Enum Constants (Self-Contained, Zero Desktop GL)
// ============================================================================
constexpr GlEnum kGlFalse                        = 0u;
constexpr GlEnum kGlTrue                         = 1u;
constexpr GlEnum kGlTriangles                    = 0x0004u;
constexpr GlEnum kGlLess                         = 0x0201u;
constexpr GlEnum kGlLequal                       = 0x0203u;
constexpr GlEnum kGlSrcAlpha                     = 0x0302u;
constexpr GlEnum kGlOneMinusSrcAlpha             = 0x0303u;
constexpr GlEnum kGlBack                         = 0x0405u;
constexpr GlEnum kGlCcw                          = 0x0901u;
constexpr GlEnum kGlCullFace                     = 0x0B44u;
constexpr GlEnum kGlDepthTest                    = 0x0B71u;
constexpr GlEnum kGlBlend                        = 0x0BE2u;
constexpr GlEnum kGlScissorTest                  = 0x0C11u;
constexpr GlEnum kGlTexture2D                    = 0x0DE1u;
constexpr GlEnum kGlUnsignedByte                 = 0x1401u;
constexpr GlEnum kGlUnsignedInt                  = 0x1405u;
constexpr GlEnum kGlFloat                        = 0x1406u;
constexpr GlEnum kGlRed                          = 0x1903u;
constexpr GlEnum kGlDepthComponent               = 0x1902u;
constexpr GlEnum kGlRgba                         = 0x1908u;
constexpr GlEnum kGlNearest                      = 0x2600u;
constexpr GlEnum kGlLinear                       = 0x2601u;
constexpr GlEnum kGlTextureMagFilter             = 0x2800u;
constexpr GlEnum kGlTextureMinFilter             = 0x2801u;
constexpr GlEnum kGlTextureWrapS                 = 0x2802u;
constexpr GlEnum kGlTextureWrapT                 = 0x2803u;
constexpr GlEnum kGlPolygonOffsetFill            = 0x8037u;
constexpr GlEnum kGlRgba8                        = 0x8058u;
constexpr GlEnum kGlClampToEdge                  = 0x812Fu;
constexpr GlEnum kGlDepthComponent16             = 0x81A5u;
constexpr GlEnum kGlDepthComponent24             = 0x81A6u;
constexpr GlEnum kGlR16F                         = 0x822Du;
constexpr GlEnum kGlR32F                         = 0x822Eu;
constexpr GlEnum kGlR32UI                        = 0x8236u;
constexpr GlEnum kGlRedInteger                   = 0x8D94u;
constexpr GlEnum kGlTexture0                     = 0x84C0u;
constexpr GlEnum kGlTextureCompareMode           = 0x884Cu;
constexpr GlEnum kGlTextureCompareFunc           = 0x884Du;
constexpr GlEnum kGlCompareRefToTexture          = 0x884Eu;
constexpr GlEnum kGlRgba16F                      = 0x881Au;
constexpr GlEnum kGlDynamicDraw                  = 0x88E8u;
constexpr GlEnum kGlUniformBuffer                = 0x8A11u;
constexpr GlEnum kGlFragmentShader               = 0x8B30u;
constexpr GlEnum kGlVertexShader                 = 0x8B31u;
constexpr GlEnum kGlCompileStatus                = 0x8B81u;
constexpr GlEnum kGlLinkStatus                   = 0x8B82u;
constexpr GlEnum kGlInfoLogLength                = 0x8B84u;
constexpr GlEnum kGlCurrentProgram               = 0x8B8Du;
constexpr GlEnum kGlVertexArrayBinding           = 0x85B5u;
constexpr GlEnum kGlActiveTexture                = 0x84E0u;
constexpr GlEnum kGlViewport                     = 0x0BA2u;
constexpr GlEnum kGlDepthWritemask               = 0x0B72u;
constexpr GlEnum kGlDepthFunc                    = 0x0B74u;
constexpr GlEnum kGlColorWritemask               = 0x0C23u;
constexpr GlEnum kGlFramebufferBinding           = 0x8CA6u;
constexpr GlEnum kGlFramebufferComplete          = 0x8CD5u;
constexpr GlEnum kGlColorAttachment0             = 0x8CE0u;
constexpr GlEnum kGlColorAttachment1             = 0x8CE1u;
constexpr GlEnum kGlDepthAttachment              = 0x8D00u;
constexpr GlEnum kGlFramebuffer                  = 0x8D40u;
constexpr GlEnum kGlRenderbuffer                 = 0x8D41u;
constexpr GlEnum kGlShaderStorageBuffer          = 0x90D2u;
constexpr GlEnum kGlVersion                      = 0x1F02u;
constexpr GlEnum kGlRenderer                     = 0x1F01u;
constexpr GlEnum kGlNone                         = 0u;

constexpr GlBitfield kGlDepthBufferBit           = 0x00000100u;
constexpr GlBitfield kGlColorBufferBit           = 0x00004000u;
constexpr GlBitfield kGlShaderStorageBarrierBit  = 0x00002000u;

constexpr GlInt kEglWidth                        = 0x3057;
constexpr GlInt kEglHeight                       = 0x3056;

// ============================================================================
// Embedded GLSL ES 3.20 Shader Source Fallbacks
// (1:1 ABI parity with mod/shaders/gles32/*.vert and *.frag)
// ============================================================================
const char* const kEmbeddedTerrainVert = R"GLSL(#version 320 es
precision highp float;
precision highp int;

const uint LOD_FLAG_HIDE_NETHER_CEILING = 1u << 2u;
const uint LOD_VFLAG_CURVATURE          = 1u << 6u;

struct LodQuad {
    uint word0;
    uint word1;
    uint word2;
};

layout(std430, binding = 0) readonly buffer LodQuadBuffer {
    LodQuad g_QuadArena[];
};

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

layout(std140, binding = 1) uniform LodSectionCB {
    ivec4 g_SecOriginAndMeta;
};

layout(location = 0) out vec3 v_WorldPos;
layout(location = 1) out vec3 v_Normal;
layout(location = 2) out vec3 v_Albedo;
layout(location = 3) out vec4 v_LightData;
layout(location = 4) flat out uint v_QuadMeta;

const uint kTriCorners[6] = uint[6](0u, 1u, 2u, 0u, 2u, 3u);

void UnpackLodQuadVertex(
    LodQuad q, uint triVertId, ivec3 secOrigin, uint blockStep,
    out vec3 outWorldPos, out vec3 outNormal, out vec3 outAlbedo,
    out float outSkyLight, out float outBlockLight, out uint outFlags, out float outAo
) {
    uint  c      = kTriCorners[triVertId];
    float lx     = float(q.word0 & 63u);
    float lz     = float((q.word0 >> 6u) & 63u);
    float ly     = float((q.word0 >> 12u) & 1023u) - 64.0;
    float wCells = float(((q.word0 >> 22u) & 63u) + 1u);
    uint  face   = (q.word0 >> 28u) & 7u;

    float hUnits  = float((q.word1 & 1023u) + 1u);
    outSkyLight   = float((q.word1 >> 10u) & 15u) * (1.0 / 15.0);
    outBlockLight = float((q.word1 >> 14u) & 15u) * (1.0 / 15.0);
    uint  baseFlg = (q.word1 >> 18u) & 15u;
    uint  dirEmit = (q.word1 >> 29u) & 1u;
    uint  coolBit = (q.word1 >> 30u) & 1u;
    outFlags      = baseFlg | (dirEmit << 3u) | (coolBit << 4u);

    float r = float(q.word2 & 255u) * (1.0 / 255.0);
    float g = float((q.word2 >> 8u) & 255u) * (1.0 / 255.0);
    float b = float((q.word2 >> 16u) & 255u) * (1.0 / 255.0);
    outAo   = float((q.word2 >> 24u) & 255u) * (1.0 / 255.0);
    outAlbedo = vec3(r * r, g * g, b * b);

    float stepF = float(max(blockStep, 1u));
    float x0    = float(secOrigin.x) + lx * stepF;
    float z0    = float(secOrigin.z) + lz * stepF;
    float x1    = x0 + ((face == 2u || face == 3u) ? stepF : (wCells * stepF));
    float z1    = z0 + ((face <= 1u) ? (hUnits * stepF) : ((face == 2u || face == 3u) ? (wCells * stepF) : stepF));
    float yTop  = ly;
    float yBot  = ly - hUnits;

    vec3 pos = vec3(x0, yTop, z0);
    vec3 nrm = vec3(0.0, 1.0, 0.0);
    if (face == 0u) {
        nrm = vec3(0.0, 1.0, 0.0);
        if      (c == 0u) pos = vec3(x0, yTop, z0);
        else if (c == 1u) pos = vec3(x0, yTop, z1);
        else if (c == 2u) pos = vec3(x1, yTop, z1);
        else              pos = vec3(x1, yTop, z0);
    } else if (face == 1u) {
        nrm = vec3(0.0, -1.0, 0.0);
        if      (c == 0u) pos = vec3(x0, yTop, z0);
        else if (c == 1u) pos = vec3(x1, yTop, z0);
        else if (c == 2u) pos = vec3(x1, yTop, z1);
        else              pos = vec3(x0, yTop, z1);
    } else if (face == 2u) {
        nrm = vec3(1.0, 0.0, 0.0);
        if      (c == 0u) pos = vec3(x1, yBot, z0);
        else if (c == 1u) pos = vec3(x1, yTop, z0);
        else if (c == 2u) pos = vec3(x1, yTop, z1);
        else              pos = vec3(x1, yBot, z1);
    } else if (face == 3u) {
        nrm = vec3(-1.0, 0.0, 0.0);
        if      (c == 0u) pos = vec3(x0, yBot, z1);
        else if (c == 1u) pos = vec3(x0, yTop, z1);
        else if (c == 2u) pos = vec3(x0, yTop, z0);
        else              pos = vec3(x0, yBot, z0);
    } else if (face == 4u) {
        nrm = vec3(0.0, 0.0, 1.0);
        if      (c == 0u) pos = vec3(x1, yBot, z1);
        else if (c == 1u) pos = vec3(x1, yTop, z1);
        else if (c == 2u) pos = vec3(x0, yTop, z1);
        else              pos = vec3(x0, yBot, z1);
    } else {
        nrm = vec3(0.0, 0.0, -1.0);
        if      (c == 0u) pos = vec3(x0, yBot, z0);
        else if (c == 1u) pos = vec3(x0, yTop, z0);
        else if (c == 2u) pos = vec3(x1, yTop, z0);
        else              pos = vec3(x1, yBot, z0);
    }
    outWorldPos = pos;
    outNormal   = nrm;
}

void EmitDegenerate() {
    gl_Position = vec4(0.0);
    v_WorldPos  = vec3(0.0);
    v_Normal    = vec3(0.0, 1.0, 0.0);
    v_Albedo    = vec3(0.0);
    v_LightData = vec4(0.0);
    v_QuadMeta  = 0u;
}

void main() {
    uint vertexId  = uint(gl_VertexID);
    uint secMeta   = uint(g_SecOriginAndMeta.w);
    uint blockStep = secMeta & 0xFFu;
    uint quadBase  = secMeta >> 8u;
    uint quadIdx   = quadBase + (vertexId / 6u);
    uint triVert   = vertexId % 6u;
    LodQuad q = g_QuadArena[quadIdx];

    if (((g_FlagsAndDim.x & LOD_FLAG_HIDE_NETHER_CEILING) != 0u) && (((q.word1 >> 31u) & 1u) != 0u)) {
        EmitDegenerate();
        return;
    }
    uint secFlags    = uint(g_SecOriginAndMeta.y);
    uint coveredMask = secFlags & 0xFu;
    if (coveredMask != 0u) {
        uint qx   = ((q.word0 & 63u) >= 32u) ? 1u : 0u;
        uint qz   = (((q.word0 >> 6u) & 63u) >= 32u) ? 1u : 0u;
        if ((coveredMask & (1u << ((qz << 1u) | qx))) != 0u) {
            EmitDegenerate();
            return;
        }
    }

    vec3  worldPos, nrm, alb;
    float skyL, blkL, ao;
    uint  flags;
    UnpackLodQuadVertex(q, triVert, g_SecOriginAndMeta.xyz, blockStep, worldPos, nrm, alb, skyL, blkL, flags, ao);

    vec3 relPos = worldPos - g_CamPos.xyz;
    if ((g_VisualFlags.x & LOD_VFLAG_CURVATURE) != 0u && g_VisualParamsA.z > 1e-8) {
        float curveD = max(0.0, length(relPos.xz) - max(g_ClipmapParams.z, 128.0));
        relPos.y -= curveD * curveD * g_VisualParamsA.z;
    }
    vec4 clipPos = g_ViewProj * vec4(relPos, 1.0);
    if ((secFlags & 0x10u) != 0u) {
        clipPos.z += 0.0008 * clipPos.w;
    }
    gl_Position = clipPos;
    v_WorldPos  = worldPos;
    v_Normal    = nrm;
    v_Albedo    = alb;
    v_LightData = vec4(skyL, blkL, ao, float(flags));
    v_QuadMeta  = (q.word1 >> 22u) & 0x3Fu;
}
)GLSL";

const char* const kEmbeddedTerrainFrag = R"GLSL(#version 320 es
precision highp float;
precision highp int;
precision highp sampler2D;
precision highp sampler2DShadow;
precision highp usampler2D;

const uint LOD_FLAG_DISTANT_SHADOWS = 1u << 0u;
const uint SPAN_FLAG_WATER          = 1u << 1u;
const uint SPAN_FLAG_FOLIAGE        = 1u << 2u;
const uint SPAN_FLAG_EMISSIVE       = 1u << 3u;
const uint SPAN_FLAG_COOL_LIGHT     = 1u << 4u;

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

float SampleTier1Shadow(vec3 worldPos, vec3 N, vec3 L) {
    float ndotl     = max(dot(N, L), 0.0);
    vec3  biasedRel = (worldPos + N * (0.35 + 1.15 * (1.0 - ndotl))) - g_ShadowOrigin.xyz;
    vec4  sc        = g_SunViewProj * vec4(biasedRel, 1.0);
    vec3  ndc       = sc.xyz / max(abs(sc.w), 1e-5);
    vec2  uv        = ndc.xy * 0.5 + 0.5;
    float z         = ndc.z  * 0.5 + 0.5;
    if (uv.x <= 0.002 || uv.x >= 0.998 || uv.y <= 0.002 || uv.y >= 0.998 || z <= 0.0 || z >= 1.0) return 1.0;
    float cmpZ = clamp(z - (0.00045 + 0.0014 * (1.0 - ndotl)), 0.0, 1.0);
    float tex  = g_ShadowParams.y;
    float sum  = 0.0;
    sum += texture(u_ShadowMap, vec3(uv + vec2(-0.70, -0.35) * tex, cmpZ));
    sum += texture(u_ShadowMap, vec3(uv + vec2( 0.70,  0.35) * tex, cmpZ));
    sum += texture(u_ShadowMap, vec3(uv + vec2(-0.35,  0.70) * tex, cmpZ));
    sum += texture(u_ShadowMap, vec3(uv + vec2( 0.35, -0.70) * tex, cmpZ));
    return sum * 0.25;
}

float SampleTier2HeightfieldShadow(vec3 worldPos, vec3 L) {
    float clipSize = max(g_ClipmapParams.x, 64.0);
    float xzLen    = length(L.xz);
    if (xzLen < 1e-3 || L.y <= 0.04) return 0.35;
    vec2  stepDir  = L.xz / xzLen;
    const float kDists[4] = float[4](18.0, 48.0, 112.0, 220.0);
    float vis = 1.0;
    for (int i = 0; i < 4; ++i) {
        vec2 uv = (worldPos.xz + stepDir * kDists[i] - g_ShadowParams.zw) / clipSize;
        if (uv.x > 0.01 && uv.x < 0.99 && uv.y > 0.01 && uv.y < 0.99) {
            float mapH = textureLod(u_HeightClipmap, uv, 0.0).r * 1023.0 - 64.0;
            float rayH = worldPos.y + kDists[i] * (L.y / xzLen) + 2.5;
            if (mapH > rayH) vis = min(vis, 1.0 - clamp((mapH - rayH) * 0.14, 0.0, 1.0) * 0.85);
        }
    }
    return vis;
}

void main() {
    vec3 N = normalize(v_Normal);
    if (g_NativeMaskParams.w != 0) {
        vec3  mw      = v_WorldPos - N * 0.05;
        ivec2 maskUv  = ivec2(floor(mw.xz * (1.0 / 16.0))) - g_NativeMaskParams.xy;
        if (maskUv.x >= 0 && maskUv.x < g_NativeMaskParams.z && maskUv.y >= 0 && maskUv.y < g_NativeMaskParams.z) {
            uint cMask = texelFetch(u_NativeChunkMask, maskUv, 0).r;
            if ((cMask & 0x80000000u) != 0u) discard;
            if (cMask != 0u) {
                int subY = clamp(int(floor(mw.y * (1.0 / 16.0))) + 4, 0, 23);
                if ((cMask & (1u << uint(subY))) != 0u) discard;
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
    bool  isWater    = (flags & SPAN_FLAG_WATER) != 0u;
    bool  isFoliage  = (flags & SPAN_FLAG_FOLIAGE) != 0u;
    bool  isEmissive = (flags & SPAN_FLAG_EMISSIVE) != 0u;
    bool  isCoolEmit = (flags & SPAN_FLAG_COOL_LIGHT) != 0u;

    float faceShade = (N.y > 0.5) ? 1.00 : ((N.y < -0.5) ? 0.68 : ((abs(N.x) > 0.5) ? 0.86 : 0.78));
    float skyL      = v_LightData.x;
    float blkL      = v_LightData.y;
    float ao        = mix(0.58, 1.00, v_LightData.z) * (isFoliage ? ((N.y > 0.5) ? 0.92 : 0.70) : 1.0);
    float ndotl     = max(dot(N, L), 0.0);

    float shadowVis = 1.0;
    if ((g_FlagsAndDim.x & LOD_FLAG_DISTANT_SHADOWS) != 0u && dimId == 0u) {
        float rShad = max(g_ShadowParams.x, 128.0);
        float t1    = (dist < rShad) ? SampleTier1Shadow(v_WorldPos, N, L) : 1.0;
        float t2    = SampleTier2HeightfieldShadow(v_WorldPos, L);
        shadowVis   = mix(1.0, mix(min(t1, mix(1.0, t2, 0.45)), t2, smoothstep(rShad * 0.75, rShad * 0.98, dist)), g_SunRadiance.w);
    }

    float scale     = (g_InteropScaleParams.x > 0.001) ? g_InteropScaleParams.x : ((g_CamPos.w > 0.001) ? g_CamPos.w : 0.25);
    float rain      = clamp(g_SkyZenith.w, 0.0, 1.0);
    float dayFactor = smoothstep(-0.08, 0.18, g_SunDir.w);
    vec3  outRgb    = vec3(0.0);

    if (dimId == 0u) {
        vec3 sunRad  = max(g_SunRadiance.rgb, vec3(0.0)) * (1.0 - 0.72 * rain);
        vec3 skyBase = max(mix(g_SkyHorizon.rgb, g_SkyZenith.rgb, 0.42), vec3(0.02)) * (1.0 - 0.32 * rain);
        vec3 direct  = v_Albedo * sunRad * (ndotl * shadowVis * 1.25 * dayFactor);
        vec3 amb     = v_Albedo * mix(vec3(0.010, 0.016, 0.026), skyBase, dayFactor) * ((0.26 + 0.74 * skyL) * faceShade * ao * 0.62);
        outRgb       = (direct + amb) * scale;
        if (isWater) {
            float fresnel = clamp(0.02 + 0.98 * pow(1.0 - clamp(dot(N, V), 0.0, 1.0), 5.0), 0.0, 1.0);
            vec3  waterC  = vec3(0.020, 0.068, 0.092) * max(skyBase, vec3(0.02)) * scale * 2.0;
            vec3  skyRefl = mix(g_SkyHorizon.rgb, g_SkyZenith.rgb, 0.45) * scale;
            outRgb        = mix(waterC, skyRefl, fresnel);
        }
    } else if (dimId == 1u) {
        outRgb = v_Albedo * vec3(0.28, 0.10, 0.08) * ((0.55 + 0.45 * faceShade) * ao * scale);
    } else {
        outRgb = v_Albedo * vec3(0.22, 0.19, 0.28) * ((0.50 + 0.50 * faceShade) * ao * shadowVis * scale);
    }

    if (isEmissive || blkL > 0.01) {
        vec3 emitTint = isCoolEmit ? vec3(0.45, 0.88, 1.00) : vec3(1.00, 0.74, 0.30);
        outRgb += (isEmissive ? mix(v_Albedo, emitTint, 0.62) * 1.85 : max(v_Albedo, vec3(0.05)) * emitTint * pow(blkL, 1.85) * 1.35) * scale;
    }

    float maxLod = max(g_ClipmapParams.w, 256.0);
    float fogT   = smoothstep(maxLod * 0.72, maxLod, dist);
    outRgb       = mix(outRgb, max(g_SkyHorizon.rgb, vec3(0.02)) * scale, fogT * 0.85);
    outColor     = vec4(max(outRgb, vec3(0.0)), isEmissive ? 1.5 : (isWater ? 0.5 : 1.0));
}
)GLSL";

const char* const kEmbeddedShadowVert = R"GLSL(#version 320 es
precision highp float;
precision highp int;

const uint LOD_FLAG_HIDE_NETHER_CEILING = 1u << 2u;

struct LodQuad { uint word0; uint word1; uint word2; };
layout(std430, binding = 0) readonly buffer LodQuadBuffer { LodQuad g_QuadArena[]; };

layout(std140, binding = 0) uniform LodFrameCB {
    mat4 g_ViewProj; mat4 g_SunViewProj; vec4 g_CamPos; vec4 g_SunDir;
    vec4 g_SunRadiance; vec4 g_SkyZenith; vec4 g_SkyHorizon; vec4 g_ShadowParams;
    vec4 g_ClipmapParams; uvec4 g_FlagsAndDim; vec4 g_CloudParams; vec4 g_VisualParamsA;
    uvec4 g_VisualFlags; vec4 g_ShadowOrigin; ivec4 g_NativeMaskParams; vec4 g_InteropScaleParams;
};
layout(std140, binding = 1) uniform LodSectionCB { ivec4 g_SecOriginAndMeta; };

const uint kTriCorners[6] = uint[6](0u, 1u, 2u, 0u, 2u, 3u);

void main() {
    uint vid       = uint(gl_VertexID);
    uint secMeta   = uint(g_SecOriginAndMeta.w);
    uint blockStep = secMeta & 0xFFu;
    LodQuad q      = g_QuadArena[(secMeta >> 8u) + (vid / 6u)];

    if (((g_FlagsAndDim.x & LOD_FLAG_HIDE_NETHER_CEILING) != 0u) && (((q.word1 >> 31u) & 1u) != 0u)) {
        gl_Position = vec4(0.0); return;
    }
    uint c      = kTriCorners[vid % 6u];
    float lx    = float(q.word0 & 63u);
    float lz    = float((q.word0 >> 6u) & 63u);
    float ly    = float((q.word0 >> 12u) & 1023u) - 64.0;
    float wC    = float(((q.word0 >> 22u) & 63u) + 1u);
    uint  face  = (q.word0 >> 28u) & 7u;
    float hU    = float((q.word1 & 1023u) + 1u);
    float sF    = float(max(blockStep, 1u));
    float x0    = float(g_SecOriginAndMeta.x) + lx * sF;
    float z0    = float(g_SecOriginAndMeta.z) + lz * sF;
    float x1    = x0 + ((face == 2u || face == 3u) ? sF : (wC * sF));
    float z1    = z0 + ((face <= 1u) ? (hU * sF) : ((face == 2u || face == 3u) ? (wC * sF) : sF));
    float yBot  = ly - hU;

    vec3 pos = vec3(x0, ly, z0);
    if (face == 0u)      pos = (c == 0u) ? vec3(x0, ly, z0) : ((c == 1u) ? vec3(x0, ly, z1) : ((c == 2u) ? vec3(x1, ly, z1) : vec3(x1, ly, z0)));
    else if (face == 1u) pos = (c == 0u) ? vec3(x0, ly, z0) : ((c == 1u) ? vec3(x1, ly, z0) : ((c == 2u) ? vec3(x1, ly, z1) : vec3(x0, ly, z1)));
    else if (face == 2u) pos = (c == 0u) ? vec3(x1, yBot, z0) : ((c == 1u) ? vec3(x1, ly, z0) : ((c == 2u) ? vec3(x1, ly, z1) : vec3(x1, yBot, z1)));
    else if (face == 3u) pos = (c == 0u) ? vec3(x0, yBot, z1) : ((c == 1u) ? vec3(x0, ly, z1) : ((c == 2u) ? vec3(x0, ly, z0) : vec3(x0, yBot, z0)));
    else if (face == 4u) pos = (c == 0u) ? vec3(x1, yBot, z1) : ((c == 1u) ? vec3(x1, ly, z1) : ((c == 2u) ? vec3(x0, ly, z1) : vec3(x0, yBot, z1)));
    else                 pos = (c == 0u) ? vec3(x0, yBot, z0) : ((c == 1u) ? vec3(x0, ly, z0) : ((c == 2u) ? vec3(x1, ly, z0) : vec3(x1, yBot, z0)));

    gl_Position = g_SunViewProj * vec4(pos - g_ShadowOrigin.xyz, 1.0);
}
)GLSL";

const char* const kEmbeddedShadowFrag = R"GLSL(#version 320 es
precision highp float;
void main() {}
)GLSL";

const char* const kEmbeddedCompositeVert = R"GLSL(#version 320 es
precision highp float;
precision highp int;
layout(location = 0) out vec2 v_Uv;
void main() {
    vec2 uv     = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    v_Uv        = uv;
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";

const char* const kEmbeddedCompositeFrag = R"GLSL(#version 320 es
precision highp float;
precision highp int;
precision highp sampler2D;

layout(std140, binding = 0) uniform LodCompositeCB {
    vec4  g_CompParams;
    vec4  g_FogColor;
    uvec4 g_Sizes;
};

layout(binding = 0) uniform sampler2D u_LodColor;
layout(binding = 1) uniform sampler2D u_LodDepth;
layout(binding = 2) uniform sampler2D u_NativeDepth;
layout(binding = 3) uniform sampler2D u_NativeColor;

layout(location = 0) in vec2 v_Uv;
layout(location = 0) out vec4 outColor;

float LinearizeNativeDepth(float d, float n, float f, uint invZ) {
    if (invZ != 0u) {
        if (d <= 1e-6) return 1e6;
        return (n * f) / max(n + d * (f - n), 1e-4);
    }
    if (d >= 1.0 - 1e-6) return 1e6;
    return (n * f) / max(f - d * (f - n), 1e-4);
}

void main() {
    ivec2 px = ivec2(gl_FragCoord.xy);
    if (px.x < 0 || px.y < 0 || px.x >= int(g_Sizes.x) || px.y >= int(g_Sizes.y)) discard;

    bool  sampleNat = (g_Sizes.z & 2u) != 0u;
    float lodDist   = texelFetch(u_LodDepth, px, 0).r;
    if (lodDist <= 1.0) {
        if (sampleNat) { outColor = texelFetch(u_NativeColor, px, 0); return; }
        discard;
    }

    float nearP   = max(g_FogColor.a, 0.025);
    float farP    = max(uintBitsToFloat(g_Sizes.w), 128.0);
    float natDist = LinearizeNativeDepth(texelFetch(u_NativeDepth, px, 0).r, nearP, farP, g_Sizes.z & 1u);
    if (natDist <= 5e5) {
        if (sampleNat) { outColor = texelFetch(u_NativeColor, px, 0); return; }
        discard;
    }

    float lodW = smoothstep(1.5, 3.0, lodDist);
    if (lodW <= 0.001) {
        if (sampleNat) { outColor = texelFetch(u_NativeColor, px, 0); return; }
        discard;
    }

    float fadeStart = max(g_CompParams.x, 24.0);
    float maxDist   = max(g_CompParams.z, fadeStart + 64.0);
    vec3  lodHdr    = max(texelFetch(u_LodColor, px, 0).rgb, vec3(0.0));
    float fogT      = clamp(1.0 - exp(-max(lodDist - min(fadeStart, 96.0), 0.0) * max(g_CompParams.w, 0.0)), 0.0, 0.90);
    float horT      = smoothstep(maxDist * 0.76, maxDist, lodDist);
    lodHdr          = mix(lodHdr, g_FogColor.rgb, clamp(max(fogT, horT), 0.0, 1.0));

    if (sampleNat) {
        vec4 natCol = texelFetch(u_NativeColor, px, 0);
        outColor    = vec4(mix(natCol.rgb, lodHdr, lodW), natCol.a);
    } else {
        outColor = vec4(lodHdr, lodW);
    }
}
)GLSL";

// RAII GL state saver so Bedrock's RenderDragon GLES 3.2 pipeline state is never perturbed.
class ScopedGlStateGuard {
public:
    explicit ScopedGlStateGuard(const Gles32ProcTable& gl) noexcept : mGl(gl) {
        if (!mGl.loaded) return;
        mGl.glGetIntegerv(kGlFramebufferBinding, &mPrevFbo);
        mGl.glGetIntegerv(kGlCurrentProgram, &mPrevProgram);
        mGl.glGetIntegerv(kGlVertexArrayBinding, &mPrevVao);
        mGl.glGetIntegerv(kGlActiveTexture, &mPrevActiveTex);
        mGl.glGetIntegerv(kGlViewport, mPrevViewport);
        mGl.glGetIntegerv(kGlDepthFunc, &mPrevDepthFunc);
        mGl.glGetBooleanv(kGlDepthWritemask, &mPrevDepthMask);
        mGl.glGetBooleanv(kGlColorWritemask, mPrevColorMask);
        mPrevBlend   = mGl.glIsEnabled(kGlBlend);
        mPrevDepth   = mGl.glIsEnabled(kGlDepthTest);
        mPrevCull    = mGl.glIsEnabled(kGlCullFace);
        mPrevScissor = mGl.glIsEnabled(kGlScissorTest);
        mPrevPolyOff = mGl.glIsEnabled(kGlPolygonOffsetFill);
    }

    ~ScopedGlStateGuard() noexcept {
        if (!mGl.loaded) return;
        mGl.glBindFramebuffer(kGlFramebuffer, static_cast<GlUint>(mPrevFbo));
        mGl.glUseProgram(static_cast<GlUint>(mPrevProgram));
        mGl.glBindVertexArray(static_cast<GlUint>(mPrevVao));
        mGl.glActiveTexture(static_cast<GlEnum>(mPrevActiveTex));
        mGl.glViewport(mPrevViewport[0], mPrevViewport[1], mPrevViewport[2], mPrevViewport[3]);
        mGl.glDepthFunc(static_cast<GlEnum>(mPrevDepthFunc));
        mGl.glDepthMask(mPrevDepthMask);
        mGl.glColorMask(mPrevColorMask[0], mPrevColorMask[1], mPrevColorMask[2], mPrevColorMask[3]);
        if (mPrevBlend)   mGl.glEnable(kGlBlend);             else mGl.glDisable(kGlBlend);
        if (mPrevDepth)   mGl.glEnable(kGlDepthTest);         else mGl.glDisable(kGlDepthTest);
        if (mPrevCull)    mGl.glEnable(kGlCullFace);          else mGl.glDisable(kGlCullFace);
        if (mPrevScissor) mGl.glEnable(kGlScissorTest);       else mGl.glDisable(kGlScissorTest);
        if (mPrevPolyOff) mGl.glEnable(kGlPolygonOffsetFill); else mGl.glDisable(kGlPolygonOffsetFill);
    }

private:
    const Gles32ProcTable& mGl;
    GlInt     mPrevFbo         = 0;
    GlInt     mPrevProgram     = 0;
    GlInt     mPrevVao         = 0;
    GlInt     mPrevActiveTex   = static_cast<GlInt>(kGlTexture0);
    GlInt     mPrevViewport[4]{ 0, 0, 0, 0 };
    GlInt     mPrevDepthFunc   = static_cast<GlInt>(kGlLess);
    GlBoolean mPrevDepthMask   = kGlTrue;
    GlBoolean mPrevColorMask[4]{ kGlTrue, kGlTrue, kGlTrue, kGlTrue };
    GlBoolean mPrevBlend       = kGlFalse;
    GlBoolean mPrevDepth       = kGlFalse;
    GlBoolean mPrevCull        = kGlFalse;
    GlBoolean mPrevScissor     = kGlFalse;
    GlBoolean mPrevPolyOff     = kGlFalse;
};

#ifndef _WIN32
void* ResolveSymbol(void* libGles, Gles32ProcTable::PFN_eglGetProcAddress eglGetProc, const char* name) noexcept {
    void* fn = nullptr;
    if (eglGetProc != nullptr) {
        fn = eglGetProc(name);
    }
    if (fn == nullptr && libGles != nullptr) {
        fn = ::dlsym(libGles, name);
    }
    if (fn == nullptr) {
        fn = ::dlsym(RTLD_DEFAULT, name);
    }
    return fn;
}
#endif

} // namespace

// ============================================================================
// Gles32SwapHook
// ============================================================================
Gles32SwapHook& Gles32SwapHook::Instance() noexcept {
    static Gles32SwapHook sInstance;
    return sInstance;
}

void Gles32SwapHook::BindOriginalSwap(Gles32ProcTable::PFN_eglSwapBuffers origSwap) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    mOrigSwap = origSwap;
}

void Gles32SwapHook::SetSwapCallback(SwapCallback cb) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    mCallback = std::move(cb);
}

void Gles32SwapHook::NotifyNativeFramebuffer(GlUint colorFbo, GlUint colorTex, GlUint depthTex, uint32_t width, uint32_t height) noexcept {
    mNativeColorFbo.store(colorFbo, std::memory_order_release);
    mNativeColorTex.store(colorTex, std::memory_order_release);
    mNativeDepthTex.store(depthTex, std::memory_order_release);
    if (width > 0u && height > 0u) {
        mNativeW.store(width, std::memory_order_release);
        mNativeH.store(height, std::memory_order_release);
    }
}

EglBoolean Gles32SwapHook::OnEglSwapBuffers(EglDisplay display, EglSurface surface) noexcept {
    auto& self = Instance();
    SwapCallback cb;
    Gles32ProcTable::PFN_eglSwapBuffers orig = nullptr;
    {
        std::lock_guard<std::mutex> lk(self.mMutex);
        cb   = self.mCallback;
        orig = self.mOrigSwap;
    }

    if (cb) {
        uint32_t w = self.mNativeW.load(std::memory_order_acquire);
        uint32_t h = self.mNativeH.load(std::memory_order_acquire);
        Gles32ProcTable procs{};
        if ((w == 0u || h == 0u) && Gles32Backend::LoadProcTable(procs) && procs.eglQuerySurface != nullptr) {
            GlInt qw = 0, qh = 0;
            if (procs.eglQuerySurface(display, surface, kEglWidth, &qw) != 0u &&
                procs.eglQuerySurface(display, surface, kEglHeight, &qh) != 0u &&
                qw > 0 && qh > 0) {
                w = static_cast<uint32_t>(qw);
                h = static_cast<uint32_t>(qh);
            }
        }
        cb(display, surface, w, h);
    }

    if (orig != nullptr) {
        return orig(display, surface);
    }
    return 1u;
}

// ============================================================================
// Gles32Backend — Dynamic Proc Loader
// ============================================================================
bool Gles32Backend::LoadProcTable(Gles32ProcTable& t) noexcept {
    if (t.loaded) return true;
#ifdef _WIN32
    // Windows builds use D3D12Backend; dynamic EGL/GLES32 is resolved at runtime on Android / Linux.
    (void)t;
    return false;
#else
    void* libEgl = ::dlopen("libEGL.so", RTLD_LAZY | RTLD_NOLOAD);
    if (!libEgl) libEgl = ::dlopen("libEGL.so.1", RTLD_LAZY | RTLD_NOLOAD);
    if (!libEgl) libEgl = ::dlopen("libEGL.so", RTLD_LAZY);
    if (!libEgl) libEgl = ::dlopen("libEGL.so.1", RTLD_LAZY);

    void* libGles = ::dlopen("libGLESv3.so", RTLD_LAZY | RTLD_NOLOAD);
    if (!libGles) libGles = ::dlopen("libGLESv2.so", RTLD_LAZY | RTLD_NOLOAD);
    if (!libGles) libGles = ::dlopen("libGLESv2.so.2", RTLD_LAZY | RTLD_NOLOAD);
    if (!libGles) libGles = ::dlopen("libGLESv3.so", RTLD_LAZY);
    if (!libGles) libGles = ::dlopen("libGLESv2.so", RTLD_LAZY);

    if (libEgl != nullptr) {
        t.eglGetProcAddress    = reinterpret_cast<Gles32ProcTable::PFN_eglGetProcAddress>(::dlsym(libEgl, "eglGetProcAddress"));
        t.eglQuerySurface      = reinterpret_cast<Gles32ProcTable::PFN_eglQuerySurface>(::dlsym(libEgl, "eglQuerySurface"));
        t.eglGetCurrentContext = reinterpret_cast<Gles32ProcTable::PFN_eglGetCurrentContext>(::dlsym(libEgl, "eglGetCurrentContext"));
        t.eglSwapBuffers       = reinterpret_cast<Gles32ProcTable::PFN_eglSwapBuffers>(::dlsym(libEgl, "eglSwapBuffers"));
    }

    auto loadFn = [&](auto& dst, const char* name) noexcept -> bool {
        void* p = ResolveSymbol(libGles, t.eglGetProcAddress, name);
        dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(p);
        return p != nullptr;
    };

    bool ok = true;
    ok &= loadFn(t.glGetIntegerv,             "glGetIntegerv");
    ok &= loadFn(t.glGetBooleanv,             "glGetBooleanv");
    ok &= loadFn(t.glIsEnabled,               "glIsEnabled");
    ok &= loadFn(t.glGetError,                "glGetError");
    ok &= loadFn(t.glGetString,               "glGetString");
    ok &= loadFn(t.glEnable,                  "glEnable");
    ok &= loadFn(t.glDisable,                 "glDisable");
    ok &= loadFn(t.glViewport,                "glViewport");
    ok &= loadFn(t.glScissor,                 "glScissor");
    ok &= loadFn(t.glDepthMask,               "glDepthMask");
    ok &= loadFn(t.glDepthFunc,               "glDepthFunc");
    ok &= loadFn(t.glColorMask,               "glColorMask");
    ok &= loadFn(t.glCullFace,                "glCullFace");
    ok &= loadFn(t.glFrontFace,               "glFrontFace");
    ok &= loadFn(t.glBlendFunc,               "glBlendFunc");
    ok &= loadFn(t.glPolygonOffset,           "glPolygonOffset");
    ok &= loadFn(t.glClearColor,              "glClearColor");
    ok &= loadFn(t.glClearDepthf,             "glClearDepthf");
    ok &= loadFn(t.glClear,                   "glClear");
    ok &= loadFn(t.glGenBuffers,              "glGenBuffers");
    ok &= loadFn(t.glDeleteBuffers,           "glDeleteBuffers");
    ok &= loadFn(t.glBindBuffer,              "glBindBuffer");
    ok &= loadFn(t.glBindBufferBase,          "glBindBufferBase");
    ok &= loadFn(t.glBufferData,              "glBufferData");
    ok &= loadFn(t.glBufferSubData,           "glBufferSubData");
    ok &= loadFn(t.glMemoryBarrier,           "glMemoryBarrier");
    ok &= loadFn(t.glGenVertexArrays,         "glGenVertexArrays");
    ok &= loadFn(t.glDeleteVertexArrays,      "glDeleteVertexArrays");
    ok &= loadFn(t.glBindVertexArray,         "glBindVertexArray");
    ok &= loadFn(t.glGenTextures,             "glGenTextures");
    ok &= loadFn(t.glDeleteTextures,          "glDeleteTextures");
    ok &= loadFn(t.glActiveTexture,           "glActiveTexture");
    ok &= loadFn(t.glBindTexture,             "glBindTexture");
    ok &= loadFn(t.glTexParameteri,           "glTexParameteri");
    ok &= loadFn(t.glTexImage2D,              "glTexImage2D");
    ok &= loadFn(t.glTexSubImage2D,           "glTexSubImage2D");
    ok &= loadFn(t.glGenRenderbuffers,        "glGenRenderbuffers");
    ok &= loadFn(t.glDeleteRenderbuffers,     "glDeleteRenderbuffers");
    ok &= loadFn(t.glBindRenderbuffer,        "glBindRenderbuffer");
    ok &= loadFn(t.glRenderbufferStorage,     "glRenderbufferStorage");
    ok &= loadFn(t.glGenFramebuffers,         "glGenFramebuffers");
    ok &= loadFn(t.glDeleteFramebuffers,      "glDeleteFramebuffers");
    ok &= loadFn(t.glBindFramebuffer,         "glBindFramebuffer");
    ok &= loadFn(t.glFramebufferTexture2D,    "glFramebufferTexture2D");
    ok &= loadFn(t.glFramebufferRenderbuffer, "glFramebufferRenderbuffer");
    ok &= loadFn(t.glDrawBuffers,             "glDrawBuffers");
    ok &= loadFn(t.glCheckFramebufferStatus,  "glCheckFramebufferStatus");
    ok &= loadFn(t.glCreateShader,            "glCreateShader");
    ok &= loadFn(t.glDeleteShader,            "glDeleteShader");
    ok &= loadFn(t.glShaderSource,            "glShaderSource");
    ok &= loadFn(t.glCompileShader,           "glCompileShader");
    ok &= loadFn(t.glGetShaderiv,             "glGetShaderiv");
    ok &= loadFn(t.glGetShaderInfoLog,        "glGetShaderInfoLog");
    ok &= loadFn(t.glCreateProgram,           "glCreateProgram");
    ok &= loadFn(t.glDeleteProgram,           "glDeleteProgram");
    ok &= loadFn(t.glAttachShader,            "glAttachShader");
    ok &= loadFn(t.glLinkProgram,             "glLinkProgram");
    ok &= loadFn(t.glGetProgramiv,            "glGetProgramiv");
    ok &= loadFn(t.glGetProgramInfoLog,       "glGetProgramInfoLog");
    ok &= loadFn(t.glUseProgram,              "glUseProgram");
    ok &= loadFn(t.glDrawArrays,              "glDrawArrays");

    t.loaded = ok;
    return ok;
#endif
}

// ============================================================================
// Gles32Backend — Lifecycle
// ============================================================================
Gles32Backend::Gles32Backend(const MobileBudget& budget) noexcept
    : mBudget(budget.Clamped()) {}

Gles32Backend::~Gles32Backend() {
    Shutdown();
}

void Gles32Backend::SetShaderDirectory(const std::filesystem::path& shaderDir) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    mShaderDir = shaderDir;
}

void Gles32Backend::SetVisibleDrawList(const std::vector<GlesDrawSectionItem>& items) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    mVisibleDrawList = items;
}

void Gles32Backend::SetCompositeParams(const GlesCompositeParams& params) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    mCompositeParams = params;
}

bool Gles32Backend::Initialize(uint32_t initialWidth, uint32_t initialHeight) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (mInitialized) return true;

    if (!LoadProcTable(mGl)) {
        core::LogError("[Gles32Backend] Failed to resolve OpenGL ES 3.2 / EGL entrypoints.");
        return false;
    }

    if (mGl.eglGetCurrentContext != nullptr && mGl.eglGetCurrentContext() == nullptr) {
        core::LogWarn("[Gles32Backend] Initialize called without a current EGL context.");
        return false;
    }

    const char* verStr = reinterpret_cast<const char*>(mGl.glGetString(kGlVersion));
    const char* renStr = reinterpret_cast<const char*>(mGl.glGetString(kGlRenderer));
    core::LogFormat(
        "INFO",
        "[Gles32Backend] Initializing on '%s' (%s) | MobileBudget: arena=%u MB, heightClip=%u^2, shadow=%s (%u^2)",
        renStr ? renStr : "unknown",
        verStr ? verStr : "unknown",
        mBudget.quadArenaBytes / (1024u * 1024u),
        mBudget.heightClipDim,
        mBudget.enableShadowMap ? "on" : "off",
        mBudget.shadowMapRes
    );

    ScopedGlStateGuard guard(mGl);

    mGl.glGenVertexArrays(1, &mEmptyVao);
    if (!CompileAllPrograms()) {
        Shutdown();
        return false;
    }
    if (!AllocateQuadArena()) {
        Shutdown();
        return false;
    }
    if (!AllocateClipmapsAndShadow()) {
        Shutdown();
        return false;
    }
    if (initialWidth > 0u && initialHeight > 0u) {
        if (!AllocateRenderTargets(initialWidth, initialHeight)) {
            Shutdown();
            return false;
        }
    }

    mInitialized = true;
    return true;
}

void Gles32Backend::Shutdown() noexcept {
    if (!mGl.loaded) {
        mInitialized = false;
        return;
    }

    DestroyRenderTargets();

    if (mShadowFbo != 0u) { mGl.glDeleteFramebuffers(1, &mShadowFbo); mShadowFbo = 0u; }
    if (mShadowTex != 0u) { mGl.glDeleteTextures(1, &mShadowTex); mShadowTex = 0u; }
    if (mHeightClipTex != 0u) { mGl.glDeleteTextures(1, &mHeightClipTex); mHeightClipTex = 0u; }
    if (mColorClipTex != 0u) { mGl.glDeleteTextures(1, &mColorClipTex); mColorClipTex = 0u; }
    if (mNativeMaskTex != 0u) { mGl.glDeleteTextures(1, &mNativeMaskTex); mNativeMaskTex = 0u; }

    if (mQuadSsbo != 0u) { mGl.glDeleteBuffers(1, &mQuadSsbo); mQuadSsbo = 0u; }
    if (mFrameUbo != 0u) { mGl.glDeleteBuffers(1, &mFrameUbo); mFrameUbo = 0u; }
    if (mSectionUbo != 0u) { mGl.glDeleteBuffers(1, &mSectionUbo); mSectionUbo = 0u; }
    if (mCompositeUbo != 0u) { mGl.glDeleteBuffers(1, &mCompositeUbo); mCompositeUbo = 0u; }
    if (mEmptyVao != 0u) { mGl.glDeleteVertexArrays(1, &mEmptyVao); mEmptyVao = 0u; }

    if (mTerrainProgram != 0u) { mGl.glDeleteProgram(mTerrainProgram); mTerrainProgram = 0u; }
    if (mShadowProgram != 0u) { mGl.glDeleteProgram(mShadowProgram); mShadowProgram = 0u; }
    if (mCompositeProgram != 0u) { mGl.glDeleteProgram(mCompositeProgram); mCompositeProgram = 0u; }

    mSlices.clear();
    mFreeBlocks.clear();
    mVisibleDrawList.clear();
    mUsedArenaBytes = 0u;
    mActiveQuads    = 0u;
    mOutW           = 0u;
    mOutH           = 0u;
    mInitialized    = false;
}

// ============================================================================
// Shaders & GPU Resource Allocation
// ============================================================================
std::string Gles32Backend::LoadShaderText(const char* filename, const char* embeddedFallback) const {
    if (!mShaderDir.empty() && filename != nullptr) {
        const std::filesystem::path fullPath = mShaderDir / filename;
        std::ifstream f(fullPath, std::ios::in | std::ios::binary);
        if (f.is_open()) {
            std::ostringstream ss;
            ss << f.rdbuf();
            if (!ss.str().empty()) {
                return ss.str();
            }
        }
    }
    return embeddedFallback ? std::string(embeddedFallback) : std::string();
}

GlUint Gles32Backend::CompileStage(GlEnum stageType, const char* filename, const char* embeddedFallback) noexcept {
    const std::string src = LoadShaderText(filename, embeddedFallback);
    if (src.empty()) return 0u;

    const GlUint shader = mGl.glCreateShader(stageType);
    if (shader == 0u) return 0u;

    const GlChar* ptr = src.c_str();
    const GlInt   len = static_cast<GlInt>(src.size());
    mGl.glShaderSource(shader, 1, &ptr, &len);
    mGl.glCompileShader(shader);

    GlInt ok = 0;
    mGl.glGetShaderiv(shader, kGlCompileStatus, &ok);
    if (ok == 0) {
        GlInt logLen = 0;
        mGl.glGetShaderiv(shader, kGlInfoLogLength, &logLen);
        std::string log(static_cast<size_t>(std::max(logLen, 1)), '\0');
        mGl.glGetShaderInfoLog(shader, logLen, nullptr, log.data());
        core::LogFormat("ERROR", "[Gles32Backend] Shader compile failed (%s): %s", filename ? filename : "embedded", log.c_str());
        mGl.glDeleteShader(shader);
        return 0u;
    }
    return shader;
}

GlUint Gles32Backend::LinkProgram(GlUint vs, GlUint fs, const char* debugName) noexcept {
    if (vs == 0u || fs == 0u) {
        if (vs != 0u) mGl.glDeleteShader(vs);
        if (fs != 0u) mGl.glDeleteShader(fs);
        return 0u;
    }

    const GlUint prog = mGl.glCreateProgram();
    mGl.glAttachShader(prog, vs);
    mGl.glAttachShader(prog, fs);
    mGl.glLinkProgram(prog);
    mGl.glDeleteShader(vs);
    mGl.glDeleteShader(fs);

    GlInt ok = 0;
    mGl.glGetProgramiv(prog, kGlLinkStatus, &ok);
    if (ok == 0) {
        GlInt logLen = 0;
        mGl.glGetProgramiv(prog, kGlInfoLogLength, &logLen);
        std::string log(static_cast<size_t>(std::max(logLen, 1)), '\0');
        mGl.glGetProgramInfoLog(prog, logLen, nullptr, log.data());
        core::LogFormat("ERROR", "[Gles32Backend] Program link failed (%s): %s", debugName ? debugName : "program", log.c_str());
        mGl.glDeleteProgram(prog);
        return 0u;
    }
    return prog;
}

bool Gles32Backend::CompileAllPrograms() noexcept {
    mTerrainProgram = LinkProgram(
        CompileStage(kGlVertexShader,   "lod_terrain.vert", kEmbeddedTerrainVert),
        CompileStage(kGlFragmentShader, "lod_terrain.frag", kEmbeddedTerrainFrag),
        "LodTerrainGLES32"
    );
    mShadowProgram = LinkProgram(
        CompileStage(kGlVertexShader,   "lod_shadow.vert", kEmbeddedShadowVert),
        CompileStage(kGlFragmentShader, "lod_shadow.frag", kEmbeddedShadowFrag),
        "LodShadowGLES32"
    );
    mCompositeProgram = LinkProgram(
        CompileStage(kGlVertexShader,   "lod_composite.vert", kEmbeddedCompositeVert),
        CompileStage(kGlFragmentShader, "lod_composite.frag", kEmbeddedCompositeFrag),
        "LodCompositeGLES32"
    );
    return mTerrainProgram != 0u && mShadowProgram != 0u && mCompositeProgram != 0u;
}

bool Gles32Backend::AllocateQuadArena() noexcept {
    mGl.glGenBuffers(1, &mQuadSsbo);
    mGl.glBindBuffer(kGlShaderStorageBuffer, mQuadSsbo);
    mGl.glBufferData(kGlShaderStorageBuffer, static_cast<GlSizeiptr>(mBudget.quadArenaBytes), nullptr, kGlDynamicDraw);
    mGl.glBindBuffer(kGlShaderStorageBuffer, 0u);

    mGl.glGenBuffers(1, &mFrameUbo);
    mGl.glBindBuffer(kGlUniformBuffer, mFrameUbo);
    mGl.glBufferData(kGlUniformBuffer, static_cast<GlSizeiptr>(sizeof(GlesFrameCBData)), nullptr, kGlDynamicDraw);

    mGl.glGenBuffers(1, &mSectionUbo);
    mGl.glBindBuffer(kGlUniformBuffer, mSectionUbo);
    mGl.glBufferData(kGlUniformBuffer, static_cast<GlSizeiptr>(sizeof(GlesSectionCBData)), nullptr, kGlDynamicDraw);

    mGl.glGenBuffers(1, &mCompositeUbo);
    mGl.glBindBuffer(kGlUniformBuffer, mCompositeUbo);
    mGl.glBufferData(kGlUniformBuffer, static_cast<GlSizeiptr>(sizeof(GlesCompositeCBData)), nullptr, kGlDynamicDraw);
    mGl.glBindBuffer(kGlUniformBuffer, 0u);

    mFreeBlocks.clear();
    mFreeBlocks.push_back(FreeBlock{ 0u, mBudget.quadArenaBytes });
    mSlices.clear();
    mUsedArenaBytes = 0u;
    mActiveQuads    = 0u;
    return mQuadSsbo != 0u && mFrameUbo != 0u && mSectionUbo != 0u && mCompositeUbo != 0u;
}

bool Gles32Backend::AllocateClipmapsAndShadow() noexcept {
    const GlSizei clipDim = static_cast<GlSizei>(mBudget.heightClipDim);

    // 512^2 R16F heightfield clipmap (core linear-filterable in OpenGL ES 3.2)
    mGl.glGenTextures(1, &mHeightClipTex);
    mGl.glBindTexture(kGlTexture2D, mHeightClipTex);
    mGl.glTexParameteri(kGlTexture2D, kGlTextureMinFilter, static_cast<GlInt>(kGlLinear));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureMagFilter, static_cast<GlInt>(kGlLinear));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapS, static_cast<GlInt>(kGlClampToEdge));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapT, static_cast<GlInt>(kGlClampToEdge));
    mGl.glTexImage2D(kGlTexture2D, 0, static_cast<GlInt>(kGlR16F), clipDim, clipDim, 0, kGlRed, kGlFloat, nullptr);

    // 512^2 RGBA8 top-color clipmap
    mGl.glGenTextures(1, &mColorClipTex);
    mGl.glBindTexture(kGlTexture2D, mColorClipTex);
    mGl.glTexParameteri(kGlTexture2D, kGlTextureMinFilter, static_cast<GlInt>(kGlLinear));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureMagFilter, static_cast<GlInt>(kGlLinear));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapS, static_cast<GlInt>(kGlClampToEdge));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapT, static_cast<GlInt>(kGlClampToEdge));
    mGl.glTexImage2D(kGlTexture2D, 0, static_cast<GlInt>(kGlRgba8), clipDim, clipDim, 0, kGlRgba, kGlUnsignedByte, nullptr);

    // 128^2 R32UI native chunk/subchunk mask
    const GlSizei maskDim = static_cast<GlSizei>(mBudget.nativeMaskDim);
    mGl.glGenTextures(1, &mNativeMaskTex);
    mGl.glBindTexture(kGlTexture2D, mNativeMaskTex);
    mGl.glTexParameteri(kGlTexture2D, kGlTextureMinFilter, static_cast<GlInt>(kGlNearest));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureMagFilter, static_cast<GlInt>(kGlNearest));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapS, static_cast<GlInt>(kGlClampToEdge));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapT, static_cast<GlInt>(kGlClampToEdge));
    mGl.glTexImage2D(kGlTexture2D, 0, static_cast<GlInt>(kGlR32UI), maskDim, maskDim, 0, kGlRedInteger, kGlUnsignedInt, nullptr);

    // Optional Tier-1 1024^2 D16 orthographic shadow map (hardware PCF via sampler2DShadow)
    if (mBudget.enableShadowMap) {
        const GlSizei sRes = static_cast<GlSizei>(mBudget.shadowMapRes);
        mGl.glGenTextures(1, &mShadowTex);
        mGl.glBindTexture(kGlTexture2D, mShadowTex);
        mGl.glTexParameteri(kGlTexture2D, kGlTextureMinFilter, static_cast<GlInt>(kGlLinear));
        mGl.glTexParameteri(kGlTexture2D, kGlTextureMagFilter, static_cast<GlInt>(kGlLinear));
        mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapS, static_cast<GlInt>(kGlClampToEdge));
        mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapT, static_cast<GlInt>(kGlClampToEdge));
        mGl.glTexParameteri(kGlTexture2D, kGlTextureCompareMode, static_cast<GlInt>(kGlCompareRefToTexture));
        mGl.glTexParameteri(kGlTexture2D, kGlTextureCompareFunc, static_cast<GlInt>(kGlLequal));
        mGl.glTexImage2D(kGlTexture2D, 0, static_cast<GlInt>(kGlDepthComponent16), sRes, sRes, 0, kGlDepthComponent, kGlUnsignedInt, nullptr);

        mGl.glGenFramebuffers(1, &mShadowFbo);
        mGl.glBindFramebuffer(kGlFramebuffer, mShadowFbo);
        mGl.glFramebufferTexture2D(kGlFramebuffer, kGlDepthAttachment, kGlTexture2D, mShadowTex, 0);
        const GlEnum noneBuf = kGlNone;
        mGl.glDrawBuffers(1, &noneBuf);
        if (mGl.glCheckFramebufferStatus(kGlFramebuffer) != kGlFramebufferComplete) {
            core::LogWarn("[Gles32Backend] Tier-1 D16 shadow FBO incomplete; falling back to heightfield-only shadows.");
            mGl.glDeleteFramebuffers(1, &mShadowFbo); mShadowFbo = 0u;
            mGl.glDeleteTextures(1, &mShadowTex); mShadowTex = 0u;
            mBudget.enableShadowMap = false;
        }
        mGl.glBindFramebuffer(kGlFramebuffer, 0u);
    }

    mGl.glBindTexture(kGlTexture2D, 0u);
    return mHeightClipTex != 0u && mColorClipTex != 0u && mNativeMaskTex != 0u;
}

bool Gles32Backend::AllocateRenderTargets(uint32_t width, uint32_t height) noexcept {
    DestroyRenderTargets();
    if (width == 0u || height == 0u) return false;

    const GlSizei w = static_cast<GlSizei>(width);
    const GlSizei h = static_cast<GlSizei>(height);

    mGl.glGenTextures(1, &mLodColorTex);
    mGl.glBindTexture(kGlTexture2D, mLodColorTex);
    mGl.glTexParameteri(kGlTexture2D, kGlTextureMinFilter, static_cast<GlInt>(kGlNearest));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureMagFilter, static_cast<GlInt>(kGlNearest));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapS, static_cast<GlInt>(kGlClampToEdge));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapT, static_cast<GlInt>(kGlClampToEdge));
    mGl.glTexImage2D(kGlTexture2D, 0, static_cast<GlInt>(kGlRgba16F), w, h, 0, kGlRgba, kGlFloat, nullptr);

    mGl.glGenTextures(1, &mLodLinearDepthTex);
    mGl.glBindTexture(kGlTexture2D, mLodLinearDepthTex);
    mGl.glTexParameteri(kGlTexture2D, kGlTextureMinFilter, static_cast<GlInt>(kGlNearest));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureMagFilter, static_cast<GlInt>(kGlNearest));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapS, static_cast<GlInt>(kGlClampToEdge));
    mGl.glTexParameteri(kGlTexture2D, kGlTextureWrapT, static_cast<GlInt>(kGlClampToEdge));
    mGl.glTexImage2D(kGlTexture2D, 0, static_cast<GlInt>(kGlR32F), w, h, 0, kGlRed, kGlFloat, nullptr);
    mGl.glBindTexture(kGlTexture2D, 0u);

    mGl.glGenRenderbuffers(1, &mLodDepthRb);
    mGl.glBindRenderbuffer(kGlRenderbuffer, mLodDepthRb);
    mGl.glRenderbufferStorage(kGlRenderbuffer, kGlDepthComponent24, w, h);
    mGl.glBindRenderbuffer(kGlRenderbuffer, 0u);

    mGl.glGenFramebuffers(1, &mTerrainFbo);
    mGl.glBindFramebuffer(kGlFramebuffer, mTerrainFbo);
    mGl.glFramebufferTexture2D(kGlFramebuffer, kGlColorAttachment0, kGlTexture2D, mLodColorTex, 0);
    mGl.glFramebufferTexture2D(kGlFramebuffer, kGlColorAttachment1, kGlTexture2D, mLodLinearDepthTex, 0);
    mGl.glFramebufferRenderbuffer(kGlFramebuffer, kGlDepthAttachment, kGlRenderbuffer, mLodDepthRb);
    const GlEnum drawBufs[2] = { kGlColorAttachment0, kGlColorAttachment1 };
    mGl.glDrawBuffers(2, drawBufs);

    const GlEnum status = mGl.glCheckFramebufferStatus(kGlFramebuffer);
    mGl.glBindFramebuffer(kGlFramebuffer, 0u);
    if (status != kGlFramebufferComplete) {
        core::LogFormat("ERROR", "[Gles32Backend] Offscreen terrain FBO incomplete (status=0x%X, %ux%u).", status, width, height);
        DestroyRenderTargets();
        return false;
    }

    mOutW = width;
    mOutH = height;
    return true;
}

void Gles32Backend::DestroyRenderTargets() noexcept {
    if (mTerrainFbo != 0u)        { mGl.glDeleteFramebuffers(1, &mTerrainFbo);        mTerrainFbo = 0u; }
    if (mLodColorTex != 0u)       { mGl.glDeleteTextures(1, &mLodColorTex);           mLodColorTex = 0u; }
    if (mLodLinearDepthTex != 0u) { mGl.glDeleteTextures(1, &mLodLinearDepthTex);     mLodLinearDepthTex = 0u; }
    if (mLodDepthRb != 0u)        { mGl.glDeleteRenderbuffers(1, &mLodDepthRb);       mLodDepthRb = 0u; }
    mOutW = 0u;
    mOutH = 0u;
}

// ============================================================================
// SSBO Free-List Suballocator (32..48 MB MobileBudget)
// ============================================================================
bool Gles32Backend::AllocArenaBytesLocked(uint32_t bytes, uint32_t& outOffset) noexcept {
    // Keep 12-byte quad alignment (multiples of sizeof(LodQuad) == 12)
    constexpr uint32_t kQuadStride = static_cast<uint32_t>(sizeof(lod::LodQuad));
    const uint32_t aligned = ((bytes + kQuadStride - 1u) / kQuadStride) * kQuadStride;
    for (size_t i = 0; i < mFreeBlocks.size(); ++i) {
        if (mFreeBlocks[i].size >= aligned) {
            outOffset = mFreeBlocks[i].offset;
            mFreeBlocks[i].offset += aligned;
            mFreeBlocks[i].size   -= aligned;
            if (mFreeBlocks[i].size == 0u) {
                mFreeBlocks.erase(mFreeBlocks.begin() + static_cast<ptrdiff_t>(i));
            }
            mUsedArenaBytes += aligned;
            return true;
        }
    }
    return false;
}

void Gles32Backend::FreeArenaBytesLocked(uint32_t offset, uint32_t size) noexcept {
    if (size == 0u) return;
    if (mUsedArenaBytes >= size) mUsedArenaBytes -= size;
    else mUsedArenaBytes = 0u;

    mFreeBlocks.push_back(FreeBlock{ offset, size });
    std::sort(mFreeBlocks.begin(), mFreeBlocks.end(), [](const FreeBlock& a, const FreeBlock& b) {
        return a.offset < b.offset;
    });
    std::vector<FreeBlock> merged;
    merged.reserve(mFreeBlocks.size());
    for (const auto& blk : mFreeBlocks) {
        if (!merged.empty() && merged.back().offset + merged.back().size == blk.offset) {
            merged.back().size += blk.size;
        } else {
            merged.push_back(blk);
        }
    }
    mFreeBlocks.swap(merged);
}

bool Gles32Backend::EvictOldestSliceLocked(uint64_t protectHash) noexcept {
    auto victim = mSlices.end();
    for (auto it = mSlices.begin(); it != mSlices.end(); ++it) {
        if (it->first == protectHash) continue;
        if (victim == mSlices.end() || it->second.lastUsedFrame < victim->second.lastUsedFrame) {
            victim = it;
        }
    }
    if (victim == mSlices.end()) return false;
    if (mActiveQuads >= victim->second.quadCount) mActiveQuads -= victim->second.quadCount;
    else mActiveQuads = 0u;
    FreeArenaBytesLocked(victim->second.byteOffset, victim->second.byteSize);
    mSlices.erase(victim);
    return true;
}

void Gles32Backend::EvictSection(uint64_t sectionHash) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    auto it = mSlices.find(sectionHash);
    if (it == mSlices.end()) return;
    if (mActiveQuads >= it->second.quadCount) mActiveQuads -= it->second.quadCount;
    else mActiveQuads = 0u;
    FreeArenaBytesLocked(it->second.byteOffset, it->second.byteSize);
    mSlices.erase(it);
}

void Gles32Backend::ClearAllSections() noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    mSlices.clear();
    mFreeBlocks.clear();
    mFreeBlocks.push_back(FreeBlock{ 0u, mBudget.quadArenaBytes });
    mUsedArenaBytes = 0u;
    mActiveQuads    = 0u;
    mShadowDirty.store(true, std::memory_order_release);
}

// ============================================================================
// Clipmap & Native Chunk Mask Uploads
// ============================================================================
bool Gles32Backend::UploadClipmaps(const float* heightNorm, const uint32_t* rgba8Colors, uint32_t dim) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mInitialized || dim != mBudget.heightClipDim) return false;
    const GlSizei d = static_cast<GlSizei>(dim);
    if (heightNorm != nullptr && mHeightClipTex != 0u) {
        mGl.glBindTexture(kGlTexture2D, mHeightClipTex);
        mGl.glTexSubImage2D(kGlTexture2D, 0, 0, 0, d, d, kGlRed, kGlFloat, heightNorm);
    }
    if (rgba8Colors != nullptr && mColorClipTex != 0u) {
        mGl.glBindTexture(kGlTexture2D, mColorClipTex);
        mGl.glTexSubImage2D(kGlTexture2D, 0, 0, 0, d, d, kGlRgba, kGlUnsignedByte, rgba8Colors);
    }
    mGl.glBindTexture(kGlTexture2D, 0u);
    return true;
}

bool Gles32Backend::UploadNativeChunkMask(const uint32_t* maskWords, uint32_t dim) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mInitialized || maskWords == nullptr || dim != mBudget.nativeMaskDim || mNativeMaskTex == 0u) return false;
    const GlSizei d = static_cast<GlSizei>(dim);
    mGl.glBindTexture(kGlTexture2D, mNativeMaskTex);
    mGl.glTexSubImage2D(kGlTexture2D, 0, 0, 0, d, d, kGlRedInteger, kGlUnsignedInt, maskWords);
    mGl.glBindTexture(kGlTexture2D, 0u);
    return true;
}

// ============================================================================
// ILodBackend — 5-Method RHI Implementation
// ============================================================================
bool Gles32Backend::UploadQuads(const LodQuadUploadBatch& batch) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mInitialized || mQuadSsbo == 0u || batch.sectionHash == 0ull) return false;

    // Replace existing slice if present
    auto existing = mSlices.find(batch.sectionHash);
    if (existing != mSlices.end()) {
        if (mActiveQuads >= existing->second.quadCount) mActiveQuads -= existing->second.quadCount;
        else mActiveQuads = 0u;
        FreeArenaBytesLocked(existing->second.byteOffset, existing->second.byteSize);
        mSlices.erase(existing);
    }

    if (batch.quadCount == 0u || batch.quads == nullptr) {
        return true;
    }

    const uint32_t byteSize = batch.quadCount * static_cast<uint32_t>(sizeof(lod::LodQuad));
    if (byteSize > mBudget.quadArenaBytes) {
        return false;
    }

    uint32_t byteOffset = 0u;
    while (!AllocArenaBytesLocked(byteSize, byteOffset)) {
        if (!EvictOldestSliceLocked(batch.sectionHash)) {
            return false;
        }
    }

    mGl.glBindBuffer(kGlShaderStorageBuffer, mQuadSsbo);
    mGl.glBufferSubData(
        kGlShaderStorageBuffer,
        static_cast<GlIntptr>(byteOffset),
        static_cast<GlSizeiptr>(byteSize),
        batch.quads
    );
    mGl.glBindBuffer(kGlShaderStorageBuffer, 0u);
    mGl.glMemoryBarrier(kGlShaderStorageBarrierBit);

    GpuSlice slice{};
    slice.sectionHash   = batch.sectionHash;
    slice.byteOffset    = byteOffset;
    slice.byteSize      = byteSize;
    slice.quadOffset    = byteOffset / static_cast<uint32_t>(sizeof(lod::LodQuad));
    slice.quadCount     = batch.quadCount;
    slice.detailLevel   = batch.detailLevel;
    slice.lastUsedFrame = mFrameCounter;

    mSlices[batch.sectionHash] = slice;
    mActiveQuads += batch.quadCount;
    mShadowDirty.store(true, std::memory_order_release);
    return true;
}

bool Gles32Backend::UploadFrameUniforms(const LodPassContext& ctx) noexcept {
    if (ctx.frameConstants == nullptr || ctx.frameConstantsSize < sizeof(GlesFrameCBData)) {
        return false;
    }
    mGl.glBindBuffer(kGlUniformBuffer, mFrameUbo);
    mGl.glBufferSubData(kGlUniformBuffer, 0, static_cast<GlSizeiptr>(sizeof(GlesFrameCBData)), ctx.frameConstants);
    mGl.glBindBuffer(kGlUniformBuffer, 0u);
    return true;
}

bool Gles32Backend::RenderShadowPass(const LodPassContext& ctx) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mInitialized || !mBudget.enableShadowMap || mShadowFbo == 0u || mShadowProgram == 0u) {
        return true; // Optional on low-end mobile devices
    }

    const bool needRefresh = mShadowDirty.load(std::memory_order_acquire) ||
                             (mFrameCounter - mLastShadowFrame) >= mBudget.shadowRefreshIntervalFrames;
    if (!needRefresh || mVisibleDrawList.empty()) {
        return true;
    }

    if (!UploadFrameUniforms(ctx)) return false;

    ScopedGlStateGuard guard(mGl);

    mGl.glBindFramebuffer(kGlFramebuffer, mShadowFbo);
    mGl.glViewport(0, 0, static_cast<GlSizei>(mBudget.shadowMapRes), static_cast<GlSizei>(mBudget.shadowMapRes));
    mGl.glDisable(kGlScissorTest);
    mGl.glDisable(kGlBlend);
    mGl.glEnable(kGlDepthTest);
    mGl.glDepthMask(kGlTrue);
    mGl.glDepthFunc(kGlLess);
    mGl.glColorMask(kGlFalse, kGlFalse, kGlFalse, kGlFalse);
    mGl.glEnable(kGlCullFace);
    mGl.glCullFace(kGlBack);
    mGl.glFrontFace(kGlCcw);
    mGl.glEnable(kGlPolygonOffsetFill);
    mGl.glPolygonOffset(1.5f, 2.0f);
    mGl.glClearDepthf(1.0f);
    mGl.glClear(kGlDepthBufferBit);

    mGl.glUseProgram(mShadowProgram);
    mGl.glBindVertexArray(mEmptyVao);
    mGl.glBindBufferBase(kGlShaderStorageBuffer, 0u, mQuadSsbo);
    mGl.glBindBufferBase(kGlUniformBuffer, 0u, mFrameUbo);
    mGl.glBindBufferBase(kGlUniformBuffer, 1u, mSectionUbo);

    for (const auto& item : mVisibleDrawList) {
        auto it = mSlices.find(item.sectionHash);
        if (it == mSlices.end() || it->second.quadCount == 0u) continue;
        it->second.lastUsedFrame = mFrameCounter;

        GlesSectionCBData sec{};
        sec.originX         = item.originX;
        sec.originYAndFlags = static_cast<int32_t>((item.coveredMask & 0xFu) | (item.isFallback ? 0x10u : 0u));
        sec.originZ         = item.originZ;
        sec.meta            = (item.blockStep & 0xFFu) | (it->second.quadOffset << 8u);

        mGl.glBindBuffer(kGlUniformBuffer, mSectionUbo);
        mGl.glBufferSubData(kGlUniformBuffer, 0, static_cast<GlSizeiptr>(sizeof(GlesSectionCBData)), &sec);
        mGl.glDrawArrays(kGlTriangles, 0, static_cast<GlSizei>(it->second.quadCount * 6u));
    }

    mShadowDirty.store(false, std::memory_order_release);
    mLastShadowFrame = mFrameCounter;
    return true;
}

bool Gles32Backend::RenderTerrainPass(const LodPassContext& ctx) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mInitialized || mTerrainProgram == 0u) return false;

    if (ctx.width > 0u && ctx.height > 0u && (ctx.width != mOutW || ctx.height != mOutH)) {
        if (!AllocateRenderTargets(ctx.width, ctx.height)) {
            return false;
        }
    }
    if (mTerrainFbo == 0u || mOutW == 0u || mOutH == 0u) return false;
    if (!UploadFrameUniforms(ctx)) return false;

    ++mFrameCounter;
    ScopedGlStateGuard guard(mGl);

    mGl.glBindFramebuffer(kGlFramebuffer, mTerrainFbo);
    mGl.glViewport(0, 0, static_cast<GlSizei>(mOutW), static_cast<GlSizei>(mOutH));
    mGl.glDisable(kGlScissorTest);
    mGl.glDisable(kGlBlend);
    mGl.glEnable(kGlDepthTest);
    mGl.glDepthMask(kGlTrue);
    mGl.glDepthFunc(kGlLess);
    mGl.glColorMask(kGlTrue, kGlTrue, kGlTrue, kGlTrue);
    mGl.glEnable(kGlCullFace);
    mGl.glCullFace(kGlBack);
    mGl.glFrontFace(kGlCcw);
    mGl.glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    mGl.glClearDepthf(1.0f);
    mGl.glClear(kGlColorBufferBit | kGlDepthBufferBit);

    mGl.glUseProgram(mTerrainProgram);
    mGl.glBindVertexArray(mEmptyVao);
    mGl.glBindBufferBase(kGlShaderStorageBuffer, 0u, mQuadSsbo);
    mGl.glBindBufferBase(kGlUniformBuffer, 0u, mFrameUbo);
    mGl.glBindBufferBase(kGlUniformBuffer, 1u, mSectionUbo);

    mGl.glActiveTexture(kGlTexture0 + 0u);
    mGl.glBindTexture(kGlTexture2D, mShadowTex);
    mGl.glActiveTexture(kGlTexture0 + 1u);
    mGl.glBindTexture(kGlTexture2D, mHeightClipTex);
    mGl.glActiveTexture(kGlTexture0 + 2u);
    mGl.glBindTexture(kGlTexture2D, mColorClipTex);
    mGl.glActiveTexture(kGlTexture0 + 3u);
    mGl.glBindTexture(kGlTexture2D, mNativeMaskTex);

    for (const auto& item : mVisibleDrawList) {
        auto it = mSlices.find(item.sectionHash);
        if (it == mSlices.end() || it->second.quadCount == 0u) continue;
        it->second.lastUsedFrame = mFrameCounter;

        GlesSectionCBData sec{};
        sec.originX         = item.originX;
        sec.originYAndFlags = static_cast<int32_t>((item.coveredMask & 0xFu) | (item.isFallback ? 0x10u : 0u));
        sec.originZ         = item.originZ;
        sec.meta            = (item.blockStep & 0xFFu) | (it->second.quadOffset << 8u);

        mGl.glBindBuffer(kGlUniformBuffer, mSectionUbo);
        mGl.glBufferSubData(kGlUniformBuffer, 0, static_cast<GlSizeiptr>(sizeof(GlesSectionCBData)), &sec);
        mGl.glDrawArrays(kGlTriangles, 0, static_cast<GlSizei>(it->second.quadCount * 6u));
    }

    return true;
}

bool Gles32Backend::CompositeOverNative(const LodCompositeContext& ctx) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mInitialized || mCompositeProgram == 0u || mLodColorTex == 0u || mLodLinearDepthTex == 0u) {
        return false;
    }

    const uint32_t w = (ctx.width > 0u) ? ctx.width : mOutW;
    const uint32_t h = (ctx.height > 0u) ? ctx.height : mOutH;
    if (w == 0u || h == 0u) return false;

    const GlUint targetFbo = (ctx.targetColor != nullptr)
        ? static_cast<GlUint>(reinterpret_cast<uintptr_t>(ctx.targetColor))
        : mCompositeParams.targetFbo;
    const GlUint nativeDepthTex = (ctx.nativeDepth != nullptr)
        ? static_cast<GlUint>(reinterpret_cast<uintptr_t>(ctx.nativeDepth))
        : Gles32SwapHook::Instance().NativeDepthTex();
    const GlUint nativeColorTex = (mCompositeParams.nativeColorTex != 0u)
        ? mCompositeParams.nativeColorTex
        : Gles32SwapHook::Instance().NativeColorTex();

    if (nativeDepthTex == 0u) {
        return false;
    }

    const bool sampleNativeColor = (nativeColorTex != 0u && targetFbo != 0u);
    uint32_t farBits = 0u;
    std::memcpy(&farBits, &mCompositeParams.farPlane, sizeof(farBits));

    GlesCompositeCBData cb{};
    cb.compParams[0] = mCompositeParams.fadeStartBlocks;
    cb.compParams[1] = mCompositeParams.fadeEndBlocks;
    cb.compParams[2] = mCompositeParams.maxLodDistBlocks;
    cb.compParams[3] = mCompositeParams.fogDensity;
    cb.fogColor[0]   = mCompositeParams.fogColor[0];
    cb.fogColor[1]   = mCompositeParams.fogColor[1];
    cb.fogColor[2]   = mCompositeParams.fogColor[2];
    cb.fogColor[3]   = mCompositeParams.nearPlane;
    cb.sizes[0]      = w;
    cb.sizes[1]      = h;
    cb.sizes[2]      = (ctx.reverseZ ? 1u : 0u) | (sampleNativeColor ? 2u : 0u);
    cb.sizes[3]      = farBits;

    ScopedGlStateGuard guard(mGl);

    mGl.glBindFramebuffer(kGlFramebuffer, targetFbo);
    mGl.glViewport(0, 0, static_cast<GlSizei>(w), static_cast<GlSizei>(h));
    mGl.glDisable(kGlScissorTest);
    mGl.glDisable(kGlDepthTest);
    mGl.glDepthMask(kGlFalse);
    mGl.glDisable(kGlCullFace);
    mGl.glColorMask(kGlTrue, kGlTrue, kGlTrue, kGlTrue);

    if (sampleNativeColor) {
        mGl.glDisable(kGlBlend);
    } else {
        mGl.glEnable(kGlBlend);
        mGl.glBlendFunc(kGlSrcAlpha, kGlOneMinusSrcAlpha);
    }

    mGl.glBindBuffer(kGlUniformBuffer, mCompositeUbo);
    mGl.glBufferSubData(kGlUniformBuffer, 0, static_cast<GlSizeiptr>(sizeof(GlesCompositeCBData)), &cb);

    mGl.glUseProgram(mCompositeProgram);
    mGl.glBindVertexArray(mEmptyVao);
    mGl.glBindBufferBase(kGlUniformBuffer, 0u, mCompositeUbo);

    mGl.glActiveTexture(kGlTexture0 + 0u);
    mGl.glBindTexture(kGlTexture2D, mLodColorTex);
    mGl.glActiveTexture(kGlTexture0 + 1u);
    mGl.glBindTexture(kGlTexture2D, mLodLinearDepthTex);
    mGl.glActiveTexture(kGlTexture0 + 2u);
    mGl.glBindTexture(kGlTexture2D, nativeDepthTex);
    if (sampleNativeColor) {
        mGl.glActiveTexture(kGlTexture0 + 3u);
        mGl.glBindTexture(kGlTexture2D, nativeColorTex);
    }

    mGl.glDrawArrays(kGlTriangles, 0, 3);
    return true;
}

bool Gles32Backend::Resize(uint32_t width, uint32_t height) noexcept {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mInitialized) return false;
    if (width == mOutW && height == mOutH) return true;
    ScopedGlStateGuard guard(mGl);
    return AllocateRenderTargets(width, height);
}

} // namespace bedrocklod::rhi
