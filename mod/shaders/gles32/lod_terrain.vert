#version 320 es
precision highp float;
precision highp int;

// BedrockLOD GLSL ES 3.20 Vertex-Pulled Terrain Shader (Zero VBO / Zero IBO)
// Matches LodQuad (12 B, std430) and LodFrameCBData (352 B, std140) 1:1 with lod_common.hlsli.

const uint LOD_FLAG_DISTANT_SHADOWS     = 1u << 0u;
const uint LOD_FLAG_VIBRANTPT_SCALE     = 1u << 1u;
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

// Exact 352-byte std140 match to bedrocklod::render::LodFrameCBData
layout(std140, binding = 0) uniform LodFrameCB {
    mat4  g_ViewProj;           //   0.. 63
    mat4  g_SunViewProj;        //  64..127
    vec4  g_CamPos;             // 128..143  xyz=cameraPos, w=hdrPreExposureScale
    vec4  g_SunDir;             // 144..159  xyz=unit sunDir, w=sunElevationSin
    vec4  g_SunRadiance;        // 160..175  rgb=linear sunRadiance, w=shadowStrength
    vec4  g_SkyZenith;          // 176..191  rgb=linear skyZenith, w=rainLevel
    vec4  g_SkyHorizon;         // 192..207  rgb=linear skyHorizon, w=timeOfDayNorm
    vec4  g_ShadowParams;       // 208..223  x=shadowRadiusBlocks, y=shadowTexelSize, z=clipOriginX, w=clipOriginZ
    vec4  g_ClipmapParams;      // 224..239  x=clipSizeBlocks, y=fadeStartBlocks, z=fadeEndBlocks, w=maxLodDistBlocks
    uvec4 g_FlagsAndDim;        // 240..255  x=flags, y=dimensionId, z=outW, w=outH
    vec4  g_CloudParams;        // 256..271  x=windOffX, y=windOffZ, z=cloudScale, w=cloudCoverage
    vec4  g_VisualParamsA;      // 272..287  x=animTimeSec, y=cloudShadowStrength, z=curvatureCoeff, w=biomeHumidity
    uvec4 g_VisualFlags;        // 288..303  x=LOD_VFLAG_*, y=packGrassShift, z=packFoliageShift, w=0
    vec4  g_ShadowOrigin;       // 304..319  xyz=mLastShadowCam locked to g_SunViewProj, w=0
    ivec4 g_NativeMaskParams;   // 320..335  x=originChunkX, y=originChunkZ, z=maskDim(128), w=valid(1/0)
    vec4  g_InteropScaleParams; // 336..351  x=lodRadianceScale, y=nightRadianceScale, z=waterReflExposure, w=cloudAltitudeBlocks
};

// 16-byte section UBO (ivec4 avoids vec3 std140 driver quirks on mobile Mali/Adreno)
layout(std140, binding = 1) uniform LodSectionCB {
    ivec4 g_SecOriginAndMeta;   // xyz=g_SecOriginBlocks, w=bitcast(g_SecMeta: low 8b=blockStep, upper 24b=quadStartIndex)
};

layout(location = 0) out vec3 v_WorldPos;
layout(location = 1) out vec3 v_Normal;
layout(location = 2) out vec3 v_Albedo;
layout(location = 3) out vec4 v_LightData; // x=skyLight, y=blockLight, z=ao, w=flags
layout(location = 4) flat out uint v_QuadMeta;

const uint kTriCorners[6] = uint[6](0u, 1u, 2u, 0u, 2u, 3u);

void UnpackLodQuadVertex(
    LodQuad q,
    uint    triVertId,
    ivec3   secOrigin,
    uint    blockStep,
    out vec3  outWorldPos,
    out vec3  outNormal,
    out vec3  outAlbedo,
    out float outSkyLight,
    out float outBlockLight,
    out uint  outFlags,
    out float outAo
) {
    uint c = kTriCorners[triVertId];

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
    float x0 = float(secOrigin.x) + lx * stepF;
    float z0 = float(secOrigin.z) + lz * stepF;
    float x1 = x0 + ((face == 2u || face == 3u) ? stepF : (wCells * stepF));
    float z1 = z0 + ((face <= 1u) ? (hUnits * stepF) : ((face == 2u || face == 3u) ? (wCells * stepF) : stepF));
    float yTop = ly;
    float yBot = ly - hUnits;

    vec3 pos = vec3(x0, yTop, z0);
    vec3 nrm = vec3(0.0, 1.0, 0.0);

    if (face == 0u) { // +Y
        nrm = vec3(0.0, 1.0, 0.0);
        if      (c == 0u) pos = vec3(x0, yTop, z0);
        else if (c == 1u) pos = vec3(x0, yTop, z1);
        else if (c == 2u) pos = vec3(x1, yTop, z1);
        else              pos = vec3(x1, yTop, z0);
    } else if (face == 1u) { // -Y
        nrm = vec3(0.0, -1.0, 0.0);
        if      (c == 0u) pos = vec3(x0, yTop, z0);
        else if (c == 1u) pos = vec3(x1, yTop, z0);
        else if (c == 2u) pos = vec3(x1, yTop, z1);
        else              pos = vec3(x0, yTop, z1);
    } else if (face == 2u) { // +X
        nrm = vec3(1.0, 0.0, 0.0);
        if      (c == 0u) pos = vec3(x1, yBot, z0);
        else if (c == 1u) pos = vec3(x1, yTop, z0);
        else if (c == 2u) pos = vec3(x1, yTop, z1);
        else              pos = vec3(x1, yBot, z1);
    } else if (face == 3u) { // -X
        nrm = vec3(-1.0, 0.0, 0.0);
        if      (c == 0u) pos = vec3(x0, yBot, z1);
        else if (c == 1u) pos = vec3(x0, yTop, z1);
        else if (c == 2u) pos = vec3(x0, yTop, z0);
        else              pos = vec3(x0, yBot, z0);
    } else if (face == 4u) { // +Z
        nrm = vec3(0.0, 0.0, 1.0);
        if      (c == 0u) pos = vec3(x1, yBot, z1);
        else if (c == 1u) pos = vec3(x1, yTop, z1);
        else if (c == 2u) pos = vec3(x0, yTop, z1);
        else              pos = vec3(x0, yBot, z1);
    } else { // -Z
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
    gl_Position = vec4(0.0, 0.0, 0.0, 0.0);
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

    // Instant F9 "Hide Nether Ceiling" toggle (word1 bit 31) with zero remeshing
    if (((g_FlagsAndDim.x & LOD_FLAG_HIDE_NETHER_CEILING) != 0u) && (((q.word1 >> 31u) & 1u) != 0u)) {
        EmitDegenerate();
        return;
    }

    // 4-bit quadrant-culled parent fallback (bits 0..3 of g_SecOriginAndMeta.y)
    uint secFlags    = uint(g_SecOriginAndMeta.y);
    uint coveredMask = secFlags & 0xFu;
    if (coveredMask != 0u) {
        uint qx   = ((q.word0 & 63u) >= 32u) ? 1u : 0u;
        uint qz   = (((q.word0 >> 6u) & 63u) >= 32u) ? 1u : 0u;
        uint qBit = 1u << ((qz << 1u) | qx);
        if ((coveredMask & qBit) != 0u) {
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
    // Parent fallback depth nudge (bit 4 of g_SecOriginAndMeta.y; standard GLES depth pushes slightly farther)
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
