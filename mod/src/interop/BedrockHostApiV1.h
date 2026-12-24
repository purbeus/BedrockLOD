#pragma once

// Pure-C ABI v1 shared between BedrockInjector.dll (priority 5 host runtime),
// VibrantPT.dll (priority 10), and BedrockLOD.dll (priority 20).
// MUST remain byte-for-byte identical across:
//   - BedrockInjector/src/host/BedrockHostApiV1.h
//   - VibrantPT/mod/src/interop/BedrockHostApiV1.h
//   - BedrockLOD/mod/src/interop/BedrockHostApiV1.h

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BEDROCK_HOST_API_ABI_V1 1u

// Bitmask values for BedrockHostWorldMetaV1::hasGeneratorSampler
#define BEDROCK_HOST_SAMPLER_OVERWORLD (1u << 0)
#define BEDROCK_HOST_SAMPLER_FLAT      (1u << 1)
#define BEDROCK_HOST_SAMPLER_NETHER    (1u << 2)
#define BEDROCK_HOST_SAMPLER_END       (1u << 3)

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

#ifdef __cplusplus
}
#endif
