#version 320 es
precision highp float;
precision highp int;

// BedrockLOD GLSL ES 3.20 Amortized Tier-1 Orthographic Shadow Vertex-Pull Shader (1024^2 D16)
// Zero VBO / Zero IBO — pulls 12-byte LodQuad directly from LodQuadBuffer via gl_VertexID / 6.

const uint LOD_FLAG_HIDE_NETHER_CEILING = 1u << 2u;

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
    ivec4 g_SecOriginAndMeta; // xyz=g_SecOriginBlocks, w=bitcast(g_SecMeta)
};

const uint kTriCorners[6] = uint[6](0u, 1u, 2u, 0u, 2u, 3u);

vec3 UnpackLodQuadWorldPos(LodQuad q, uint triVertId, ivec3 secOrigin, uint blockStep) {
    uint  c      = kTriCorners[triVertId];
    float lx     = float(q.word0 & 63u);
    float lz     = float((q.word0 >> 6u) & 63u);
    float ly     = float((q.word0 >> 12u) & 1023u) - 64.0;
    float wCells = float(((q.word0 >> 22u) & 63u) + 1u);
    uint  face   = (q.word0 >> 28u) & 7u;
    float hUnits = float((q.word1 & 1023u) + 1u);

    float stepF = float(max(blockStep, 1u));
    float x0    = float(secOrigin.x) + lx * stepF;
    float z0    = float(secOrigin.z) + lz * stepF;
    float x1    = x0 + ((face == 2u || face == 3u) ? stepF : (wCells * stepF));
    float z1    = z0 + ((face <= 1u) ? (hUnits * stepF) : ((face == 2u || face == 3u) ? (wCells * stepF) : stepF));
    float yTop  = ly;
    float yBot  = ly - hUnits;

    if (face == 0u) {
        if      (c == 0u) return vec3(x0, yTop, z0);
        else if (c == 1u) return vec3(x0, yTop, z1);
        else if (c == 2u) return vec3(x1, yTop, z1);
        else              return vec3(x1, yTop, z0);
    } else if (face == 1u) {
        if      (c == 0u) return vec3(x0, yTop, z0);
        else if (c == 1u) return vec3(x1, yTop, z0);
        else if (c == 2u) return vec3(x1, yTop, z1);
        else              return vec3(x0, yTop, z1);
    } else if (face == 2u) {
        if      (c == 0u) return vec3(x1, yBot, z0);
        else if (c == 1u) return vec3(x1, yTop, z0);
        else if (c == 2u) return vec3(x1, yTop, z1);
        else              return vec3(x1, yBot, z1);
    } else if (face == 3u) {
        if      (c == 0u) return vec3(x0, yBot, z1);
        else if (c == 1u) return vec3(x0, yTop, z1);
        else if (c == 2u) return vec3(x0, yTop, z0);
        else              return vec3(x0, yBot, z0);
    } else if (face == 4u) {
        if      (c == 0u) return vec3(x1, yBot, z1);
        else if (c == 1u) return vec3(x1, yTop, z1);
        else if (c == 2u) return vec3(x0, yTop, z1);
        else              return vec3(x0, yBot, z1);
    } else {
        if      (c == 0u) return vec3(x0, yBot, z0);
        else if (c == 1u) return vec3(x0, yTop, z0);
        else if (c == 2u) return vec3(x1, yTop, z0);
        else              return vec3(x1, yBot, z0);
    }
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
        gl_Position = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    uint coveredMask = uint(g_SecOriginAndMeta.y) & 0xFu;
    if (coveredMask != 0u) {
        uint qx   = ((q.word0 & 63u) >= 32u) ? 1u : 0u;
        uint qz   = (((q.word0 >> 6u) & 63u) >= 32u) ? 1u : 0u;
        uint qBit = 1u << ((qz << 1u) | qx);
        if ((coveredMask & qBit) != 0u) {
            gl_Position = vec4(0.0, 0.0, 0.0, 0.0);
            return;
        }
    }

    vec3 worldPos = UnpackLodQuadWorldPos(q, triVert, g_SecOriginAndMeta.xyz, blockStep);
    vec3 relPos   = worldPos - g_ShadowOrigin.xyz;
    gl_Position   = g_SunViewProj * vec4(relPos, 1.0);
}
