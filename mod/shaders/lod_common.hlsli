#ifndef BEDROCKLOD_COMMON_HLSLI
#define BEDROCKLOD_COMMON_HLSLI

static const uint LOD_FLAG_DISTANT_SHADOWS     = 1u << 0;
static const uint LOD_FLAG_VIBRANTPT_SCALE     = 1u << 1;
static const uint LOD_FLAG_HIDE_NETHER_CEILING = 1u << 2;

static const uint LOD_VFLAG_WATER_RIPPLES      = 1u << 0;
static const uint LOD_VFLAG_WATER_ABSORPTION   = 1u << 1;
static const uint LOD_VFLAG_PROC_FLORA         = 1u << 2;
static const uint LOD_VFLAG_MICRO_DETAIL       = 1u << 3;
static const uint LOD_VFLAG_EMISSIVE_GLOW      = 1u << 4;
static const uint LOD_VFLAG_CLOUD_SHADOWS      = 1u << 5;
static const uint LOD_VFLAG_CURVATURE          = 1u << 6;
static const uint LOD_VFLAG_DITHER_TRACER      = 1u << 7;
static const uint LOD_VFLAG_WATER_REFLECTIONS  = 1u << 8;

static const uint SPAN_FLAG_SOLID      = 1u << 0;
static const uint SPAN_FLAG_WATER      = 1u << 1;
static const uint SPAN_FLAG_FOLIAGE    = 1u << 2;
static const uint SPAN_FLAG_EMISSIVE   = 1u << 3;
static const uint SPAN_FLAG_COOL_LIGHT = 1u << 4;

struct LodQuad {
    uint word0;
    uint word1;
    uint word2;
};

cbuffer LodFrameCB : register(b0) {
    row_major float4x4 g_ViewProj;
    row_major float4x4 g_SunViewProj;
    float4             g_CamPos;        // xyz=cameraPos, w=hdrPreExposureScale
    float4             g_SunDir;        // xyz=unit sunDir, w=sunElevationSin
    float4             g_SunRadiance;   // rgb=linear sunRadiance, w=shadowStrength
    float4             g_SkyZenith;     // rgb=linear skyZenith, w=rainLevel
    float4             g_SkyHorizon;    // rgb=linear skyHorizon, w=timeOfDayNorm
    float4             g_ShadowParams;  // x=shadowRadiusBlocks, y=shadowTexelSize, z=clipOriginX, w=clipOriginZ
    float4             g_ClipmapParams; // x=clipSizeBlocks, y=fadeStartBlocks, z=fadeEndBlocks, w=maxLodDistBlocks
    uint4              g_FlagsAndDim;   // x=flags, y=dimensionId, z=outW, w=outH
    float4             g_CloudParams;   // x=windOffX, y=windOffZ, z=cloudScale, w=cloudCoverage
    float4             g_VisualParamsA; // x=animTimeSec, y=cloudShadowStrength, z=curvatureCoeff, w=biomeHumidity
    uint4              g_VisualFlags;      // x=LOD_VFLAG_*, y=packGrassShift, z=packFoliageShift, w=0
    float4             g_ShadowOrigin;       // xyz=mLastShadowCam locked to g_SunViewProj, w=0
    int4               g_NativeMaskParams;   // x=originChunkX, y=originChunkZ, z=maskDim(128), w=valid(1/0)
    float4             g_InteropScaleParams; // x=lodRadianceScale, y=nightRadianceScale, z=waterReflExposure, w=cloudAltitudeBlocks
};

cbuffer LodSectionCB : register(b1) {
    int3 g_SecOriginBlocks;
    uint g_SecMeta; // low 8 bits = blockStep (1<<dl), upper 24 bits = quadStartIndex
};

void UnpackLodQuadVertex(
    LodQuad q,
    uint    triVertId, // 0..5
    int3    secOrigin,
    uint    blockStep,
    out float3 outWorldPos,
    out float3 outNormal,
    out float3 outAlbedo,
    out float  outSkyLight,
    out float  outBlockLight,
    out uint   outFlags,
    out float  outAo
) {
    // 2 triangles per quad: (0,1,2) and (0,2,3)
    static const uint kTriCorners[6] = { 0u, 1u, 2u, 0u, 2u, 3u };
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
    // Approximate sRGB -> linear
    outAlbedo = float3(r * r, g * g, b * b);

    float stepF = float(max(blockStep, 1u));
    float x0 = float(secOrigin.x) + lx * stepF;
    float z0 = float(secOrigin.z) + lz * stepF;
    float x1 = x0 + ((face == 2u || face == 3u) ? stepF : (wCells * stepF));
    float z1 = z0 + ((face <= 1u) ? (hUnits * stepF) : ((face == 2u || face == 3u) ? (wCells * stepF) : stepF));
    float yTop = ly;
    float yBot = ly - hUnits;

    float3 pos = float3(x0, yTop, z0);
    float3 nrm = float3(0.0, 1.0, 0.0);

    if (face == 0u) { // +Y
        nrm = float3(0.0, 1.0, 0.0);
        if      (c == 0u) pos = float3(x0, yTop, z0);
        else if (c == 1u) pos = float3(x0, yTop, z1);
        else if (c == 2u) pos = float3(x1, yTop, z1);
        else              pos = float3(x1, yTop, z0);
    } else if (face == 1u) { // -Y
        nrm = float3(0.0, -1.0, 0.0);
        if      (c == 0u) pos = float3(x0, yTop, z0);
        else if (c == 1u) pos = float3(x1, yTop, z0);
        else if (c == 2u) pos = float3(x1, yTop, z1);
        else              pos = float3(x0, yTop, z1);
    } else if (face == 2u) { // +X
        nrm = float3(1.0, 0.0, 0.0);
        if      (c == 0u) pos = float3(x1, yBot, z0);
        else if (c == 1u) pos = float3(x1, yTop, z0);
        else if (c == 2u) pos = float3(x1, yTop, z1);
        else              pos = float3(x1, yBot, z1);
    } else if (face == 3u) { // -X
        nrm = float3(-1.0, 0.0, 0.0);
        if      (c == 0u) pos = float3(x0, yBot, z1);
        else if (c == 1u) pos = float3(x0, yTop, z1);
        else if (c == 2u) pos = float3(x0, yTop, z0);
        else              pos = float3(x0, yBot, z0);
    } else if (face == 4u) { // +Z
        nrm = float3(0.0, 0.0, 1.0);
        if      (c == 0u) pos = float3(x1, yBot, z1);
        else if (c == 1u) pos = float3(x1, yTop, z1);
        else if (c == 2u) pos = float3(x0, yTop, z1);
        else              pos = float3(x0, yBot, z1);
    } else { // -Z
        nrm = float3(0.0, 0.0, -1.0);
        if      (c == 0u) pos = float3(x0, yBot, z0);
        else if (c == 1u) pos = float3(x0, yTop, z0);
        else if (c == 2u) pos = float3(x1, yTop, z0);
        else              pos = float3(x1, yBot, z0);
    }

    outWorldPos = pos;
    outNormal   = nrm;
}

#endif
