#version 320 es
precision highp float;
precision highp int;
precision highp sampler2D;

// BedrockLOD GLSL ES 3.20 Fullscreen Depth-Tested Composite over Native Simple-Mode Color + Depth
// Supports both direct alpha-blend over bound native FBO (flags bit 1 == 0)
// and explicit texture composite reading u_NativeColor (flags bit 1 != 0).

layout(std140, binding = 0) uniform LodCompositeCB {
    vec4  g_CompParams; // x=fadeStartBlocks, y=fadeEndBlocks, z=maxLodDistBlocks, w=fogDensity
    vec4  g_FogColor;   // rgb=linear fogColor, a=nearPlane
    uvec4 g_Sizes;      // x=width, y=height, z=bit0:reverseZ | bit1:sampleNativeColorTex, w=floatBitsToUint(farPlane)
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
    if (px.x < 0 || px.y < 0 || px.x >= int(g_Sizes.x) || px.y >= int(g_Sizes.y)) {
        discard;
    }

    bool sampleNativeTex = (g_Sizes.z & 2u) != 0u;
    uint invZ            = g_Sizes.z & 1u;

    float lodDist = texelFetch(u_LodDepth, px, 0).r;
    if (lodDist <= 1.0) {
        if (sampleNativeTex) {
            outColor = texelFetch(u_NativeColor, px, 0);
            return;
        }
        discard;
    }

    float fadeStart = max(g_CompParams.x, 24.0);
    float fadeEnd   = max(g_CompParams.y, fadeStart + 8.0);
    float maxDist   = max(g_CompParams.z, fadeEnd + 64.0);
    float nearP     = max(g_FogColor.a, 0.025);
    float farP      = max(uintBitsToFloat(g_Sizes.w), 128.0);

    float rawNatD   = texelFetch(u_NativeDepth, px, 0).r;
    float natDist   = LinearizeNativeDepth(rawNatD, nearP, farP, invZ);
    bool  natSky    = (natDist > 5e5);

    // Strict hardware-depth occlusion: native chunks ALWAYS win 100%
    if (!natSky) {
        if (sampleNativeTex) {
            outColor = texelFetch(u_NativeColor, px, 0);
            return;
        }
        discard;
    }

    float lodWeight = smoothstep(1.5, 3.0, lodDist);
    if (lodWeight <= 0.001) {
        if (sampleNativeTex) {
            outColor = texelFetch(u_NativeColor, px, 0);
            return;
        }
        discard;
    }

    vec3  lodHdr = max(texelFetch(u_LodColor, px, 0).rgb, vec3(0.0));
    float fogT   = clamp(1.0 - exp(-max(lodDist - min(fadeStart, 96.0), 0.0) * max(g_CompParams.w, 0.0)), 0.0, 0.90);
    float horT   = smoothstep(maxDist * 0.76, maxDist, lodDist);
    lodHdr       = mix(lodHdr, g_FogColor.rgb, clamp(max(fogT, horT), 0.0, 1.0));

    if (sampleNativeTex) {
        vec4 natCol = texelFetch(u_NativeColor, px, 0);
        outColor    = vec4(mix(natCol.rgb, lodHdr, lodWeight), natCol.a);
    } else {
        outColor = vec4(lodHdr, lodWeight);
    }
}
