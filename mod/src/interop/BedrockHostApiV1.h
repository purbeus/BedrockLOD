#pragma once

// Pure-C ABI v1 + v2 shared between BedrockInjector.dll (priority 5 host runtime),
// VibrantPT.dll (priority 10), and BedrockLOD.dll (priority 20).
// MUST remain byte-for-byte identical across:
//   - BedrockInjector/src/host/BedrockHostApiV1.h
//   - VibrantPT/mod/src/interop/BedrockHostApiV1.h
//   - BedrockLOD/mod/src/interop/BedrockHostApiV1.h

#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BEDROCK_HOST_API_ABI_V1 1u
#define BEDROCK_HOST_API_ABI_V2 2u

// Bitmask values for BedrockHostWorldMetaV1::hasGeneratorSampler & BedrockHostDimensionInfoV2::samplerCaps
#define BEDROCK_HOST_SAMPLER_OVERWORLD (1u << 0)
#define BEDROCK_HOST_SAMPLER_FLAT      (1u << 1)
#define BEDROCK_HOST_SAMPLER_NETHER    (1u << 2)
#define BEDROCK_HOST_SAMPLER_END       (1u << 3)
#define BEDROCK_HOST_SAMPLER_3D_EXACT  (1u << 4)

// Surface class values for BedrockHostTerrainSampleV1::surfaceClass
#define BEDROCK_SURFACE_GRASS      0u
#define BEDROCK_SURFACE_SAND       1u
#define BEDROCK_SURFACE_RED_SAND   2u
#define BEDROCK_SURFACE_SNOW       3u
#define BEDROCK_SURFACE_STONE      4u
#define BEDROCK_SURFACE_PODZOL     5u
#define BEDROCK_SURFACE_MYCELIUM   6u
#define BEDROCK_SURFACE_MUD        7u
#define BEDROCK_SURFACE_GRAVEL     8u
#define BEDROCK_SURFACE_TERRACOTTA 9u
#define BEDROCK_SURFACE_ICE        10u
#define BEDROCK_SURFACE_WATER      11u

// Biome canopy / dimension flora species IDs (V1 flags[7:4] for 0..13 Overworld; V2 treeKind for 0..17 all dims)
#define BEDROCK_TREE_NONE              0u
#define BEDROCK_TREE_PLAINS_SPARSE     1u
#define BEDROCK_TREE_FOREST_OAK        2u
#define BEDROCK_TREE_BIRCH             3u
#define BEDROCK_TREE_DARK_FOREST       4u
#define BEDROCK_TREE_TAIGA_SPRUCE      5u
#define BEDROCK_TREE_JUNGLE_EMERGENT   6u
#define BEDROCK_TREE_SAVANNA_ACACIA    7u
#define BEDROCK_TREE_CHERRY_GROVE      8u
#define BEDROCK_TREE_SWAMP_MANGROVE    9u
#define BEDROCK_TREE_PALE_GARDEN       10u
#define BEDROCK_TREE_SNOWY_TAIGA       11u
#define BEDROCK_TREE_OLD_GROWTH_SPRUCE 12u
#define BEDROCK_TREE_FLOWER_FOREST     13u
#define BEDROCK_TREE_CRIMSON_FUNGI     14u
#define BEDROCK_TREE_WARPED_FUNGI      15u
#define BEDROCK_TREE_BASALT_PILLARS    16u
#define BEDROCK_TREE_END_CHORUS        17u

// Flag bits for BedrockHostTerrainSampleV1::flags
#define BEDROCK_SAMPLE_FLAG_VALID      (1u << 0)
#define BEDROCK_SAMPLE_FLAG_UNDERWATER (1u << 1)
#define BEDROCK_SAMPLE_FLAG_FLAT       (1u << 2)
#define BEDROCK_SAMPLE_FLAG_BIOME_RGB  (1u << 3)

typedef struct BedrockHostWorldMetaV1 {
    uint32_t structSize;
    uint32_t abiVersion;
    int64_t  randomSeed;
    int32_t  generatorType;          // 0=Old, 1=Infinite, 2=Flat, 5=Void, -1=Unknown
    int32_t  dimensionId;            // 0=Overworld, 1=Nether, 2=End, -1=Unknown
    int32_t  spawnX;
    int32_t  spawnY;
    int32_t  spawnZ;
    int32_t  nativeRenderDistChunks; // 0 if unavailable
    uint32_t hasGeneratorSampler;    // BEDROCK_HOST_SAMPLER_* bitmask
    uint32_t isLocalServer;          // 1 if integrated server WorldGenerator is active
    char     levelName[128];
    char     worldFolderId[128];
    char     flatLayersJson[512];
} BedrockHostWorldMetaV1;

typedef struct BedrockHostTerrainSampleV1 {
    int16_t  surfaceY;
    int16_t  seaLevel;
    uint16_t biomeId;
    uint8_t  surfaceClass;
    uint8_t  flags;
    uint32_t rgb24;                  // 0x00RRGGBB pre-resolved surface albedo
} BedrockHostTerrainSampleV1;

typedef struct BedrockHostApiV1 {
    uint32_t structSize;
    uint32_t abiVersion;

    uint32_t (*IsWorldActive)(void);
    uint64_t (*GetWorldEpoch)(void);
    int32_t  (*GetWorldMetadata)(BedrockHostWorldMetaV1* outMeta);

    // Samples a gridDim x gridDim horizontal grid starting at (originBlockX, originBlockZ)
    // with stride stepBlocks (in world blocks). outSamples must hold gridDim * gridDim elements.
    // Returns 1 on success (>= 1 valid sample), 0 if unsupported/unavailable.
    int32_t (*SampleTerrainGrid)(
        int32_t                     dimId,
        int32_t                     originBlockX,
        int32_t                     originBlockZ,
        uint32_t                    stepBlocks,
        uint32_t                    gridDim,
        BedrockHostTerrainSampleV1* outSamples
    );

    // Called by VibrantPT (or BedrockLOD in standalone mode) to report client Dimension*/ILevel*
    // without installing competing camera hooks in BedrockInjector.dll.
    void (*NotifyActiveDimension)(void* dimPtr, void* levelPtr, int32_t dimId);
    void (*NotifyWorldReset)(int32_t newDimId);

    // Unified thread-safe logging into BedrockRuntime\logs\bedrockinjector.log
    // Format: [HH:MM:SS.mmm] [modTag] [level] message
    void (*LogMessage)(const char* modTag, const char* level, const char* message);

    // Shared thread-local SEH probe depth counters across all 3 DLLs to suppress
    // intentional SEH-caught probes in the unified VEH crash handler.
    void (*BeginSehProbe)(void);
    void (*EndSehProbe)(void);
} BedrockHostApiV1;

typedef const BedrockHostApiV1* (*PFN_BedrockInjector_QueryHostApiV1)(uint32_t abiVersion);

// ============================================================================
// BedrockHostApiV2 — Java-Style Multi-Dimension 3D Density + Resource Pack Registry
// ============================================================================

#define BEDROCK_HOST_MAX_SPANS 4u

// Dimension flags for BedrockHostDimensionInfoV2::flags
#define BEDROCK_DIM_FLAG_HAS_CEILING   (1u << 0)
#define BEDROCK_DIM_FLAG_HAS_SKYLIGHT  (1u << 1)
#define BEDROCK_DIM_FLAG_NETHER        (1u << 2)
#define BEDROCK_DIM_FLAG_END           (1u << 3)
#define BEDROCK_DIM_FLAG_FLAT          (1u << 4)

// Span flags for BedrockHostSpanV2::flags & BedrockHostBlockVisualV2::flags
#define BEDROCK_SPAN_FLAG_SOLID        (1u << 0)
#define BEDROCK_SPAN_FLAG_WATER        (1u << 1)
#define BEDROCK_SPAN_FLAG_FOLIAGE      (1u << 2)
#define BEDROCK_SPAN_FLAG_EMISSIVE     (1u << 3)
#define BEDROCK_SPAN_FLAG_LAVA         (1u << 4)
#define BEDROCK_SPAN_FLAG_COOL_LIGHT   (1u << 5)
#define BEDROCK_SPAN_FLAG_GRASS_SIDE   (1u << 6)
#define BEDROCK_SPAN_FLAG_CEILING      (1u << 7) // Nether ceiling span (supports instant F9 hide toggle)

// Quality flags for BedrockHostApiV2::SampleColumnGridV2
#define BEDROCK_SAMPLE_QUALITY_COARSE_2D 0u
#define BEDROCK_SAMPLE_QUALITY_EXACT_3D  1u // Invokes real Mojang 3D prepareHeights / density grid

// Biome flags for BedrockHostBiomeVisualV2::flags
#define BEDROCK_BIOME_FLAG_WATER       (1u << 0)
#define BEDROCK_BIOME_FLAG_SNOWY       (1u << 1)
#define BEDROCK_BIOME_FLAG_ARID        (1u << 2)
#define BEDROCK_BIOME_FLAG_NETHER      (1u << 3)
#define BEDROCK_BIOME_FLAG_END         (1u << 4)

typedef struct BedrockHostDimensionInfoV2 {
    uint32_t structSize;
    uint32_t abiVersion;
    int32_t  dimensionId;
    int32_t  minY;
    int32_t  maxY;
    int32_t  seaLevel;
    uint32_t flags;       // BEDROCK_DIM_FLAG_*
    uint32_t samplerCaps; // BEDROCK_HOST_SAMPLER_*
} BedrockHostDimensionInfoV2;

typedef struct BedrockHostSpanV2 {
    int16_t  yBottom;     // Inclusive bottom world Y (-64..319)
    int16_t  yTop;        // Inclusive top world Y (yTop >= yBottom)
    uint32_t topRgb24;    // Active-pack & biome-tinted top face 0x00RRGGBB
    uint32_t sideRgb24;   // Active-pack & biome-tinted side face 0x00RRGGBB
    uint16_t biomeId;     // Mojang Biome::mId
    uint8_t  flags;       // BEDROCK_SPAN_FLAG_*
    uint8_t  blockLight4; // 0..15 (15 for lava/glowstone/shroomlight)
} BedrockHostSpanV2;

typedef struct BedrockHostColumnV2 {
    uint8_t           spanCount;  // 0..BEDROCK_HOST_MAX_SPANS
    uint8_t           treeKind;   // Biome canopy hint (0..10)
    uint16_t          biomeId;    // Surface/primary biome ID
    BedrockHostSpanV2 spans[BEDROCK_HOST_MAX_SPANS];
} BedrockHostColumnV2;

typedef struct BedrockHostBlockVisualV2 {
    uint32_t topRgb24;     // 0x00RRGGBB average top texture color from active pack stack
    uint32_t sideRgb24;    // 0x00RRGGBB average side texture color from active pack stack
    uint32_t cutoutMaskId; // 1-based mask ID in shared 16x16 cutout table (0 = opaque)
    uint8_t  tintMode;     // 0=none, 1=grass, 2=foliage, 3=water, 4=spruce, 5=birch
    uint8_t  flags;        // BEDROCK_SPAN_FLAG_*
    uint8_t  blockLight4;  // 0..15
    uint8_t  valid;        // 1 if resolved from active resource packs
} BedrockHostBlockVisualV2;

typedef struct BedrockHostBiomeVisualV2 {
    uint16_t biomeId;
    uint16_t flags;        // BEDROCK_BIOME_FLAG_*
    uint32_t grassRgb24;   // Pack-resolved grass colormap RGB
    uint32_t foliageRgb24; // Pack-resolved foliage colormap RGB
    uint32_t waterRgb24;   // Biome water tint RGB
    char     name[48];
} BedrockHostBiomeVisualV2;

typedef struct BedrockHostApiV2 {
    uint32_t structSize;
    uint32_t abiVersion;

    const BedrockHostApiV1* v1;

    int32_t (*GetDimensionInfo)(int32_t dimId, BedrockHostDimensionInfoV2* outInfo);

    // Multi-dimension, multi-span 3D terrain + biome sampler (Overworld, Nether, The End, Superflat).
    // outCols must hold gridDim * gridDim elements. Returns 1 if >= 1 column populated.
    int32_t (*SampleColumnGridV2)(
        int32_t              dimId,
        int32_t              originBlockX,
        int32_t              originBlockZ,
        uint32_t             stepBlocks,
        uint32_t             gridDim,
        uint32_t             qualityFlags,
        BedrockHostColumnV2* outCols
    );

    // Active resource-pack visual registry (vanilla .brarchive + global + world packs)
    uint32_t (*GetBlockVisualEpoch)(void);
    int32_t  (*QueryBlockVisualByName)(const char* fullName, BedrockHostBlockVisualV2* outVis);
    int32_t  (*QueryBiomeVisualById)(uint16_t biomeId, BedrockHostBiomeVisualV2* outVis);

    // Shared 16x16 cutout bitmask buffer (8 x uint32_t per mask; index 0 = all-ones dummy)
    int32_t  (*GetCutoutMaskBuffer)(const uint32_t** outWords, uint32_t* outWordCount, uint32_t* outMaskCount);
    uint32_t (*LookupCutoutMaskId)(const char* shortName);

    // Report active world directory path so world-specific resource_packs/ are layered on top of global packs
    void (*NotifyActiveWorldPath)(const wchar_t* worldDirPath);

    // Authoritative live client Dimension::mChunkSource query (Realms & Local Worlds).
    // Scans [originChunkX..originChunkX+gridDim-1] x [originChunkZ..originChunkZ+gridDim-1]
    // clamped to scanRadiusChunks around (centerChunkX, centerChunkZ), filling outLoadedMask (gridDim*gridDim):
    //   bit 31 (0x80000000u) = LevelChunk is currently loaded in client Dimension::mChunkSource
    //   bits 0..23           = non-empty SubChunk storage present for cy = -4..+19
    // Returns loaded chunk count (>= 0), or -1 if no active Dimension::mChunkSource is bound.
    int32_t (*QueryLoadedChunkGridV2)(
        int32_t   dimId,
        int32_t   originChunkX,
        int32_t   originChunkZ,
        uint32_t  gridDim,
        int32_t   centerChunkX,
        int32_t   centerChunkZ,
        uint32_t  scanRadiusChunks,
        uint32_t* outLoadedMask
    );
} BedrockHostApiV2;

typedef const BedrockHostApiV2* (*PFN_BedrockInjector_QueryHostApiV2)(uint32_t abiVersion);

#ifdef __cplusplus
}
#endif
