#pragma once

// Pure-C ABI v3 extension shared between BedrockInjector.dll (priority 5 host runtime),
// VibrantPT.dll (priority 10), and BedrockLOD.dll (priority 20).
// MUST remain byte-for-byte identical across:
//   - BedrockInjector/src/host/BedrockHostApiV3.h
//   - VibrantPT/mod/src/interop/BedrockHostApiV3.h
//   - BedrockLOD/mod/src/interop/BedrockHostApiV3.h

#include "BedrockHostApiV1.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BEDROCK_HOST_API_ABI_V3 3u

// Bitmask flags for BedrockHostApiV3::SetPassSkipFlags / GetPassSkipFlags
#define HOST_SKIP_SHADOW_CASCADES    (1u << 0) // Skip native shadow-cascade RenderChunkTerrain CPU submission
#define HOST_SKIP_DEAD_VV_STAGES     (1u << 1) // Enable dead Vibrant Visuals stage tracking/suppression
#define HOST_DISABLE_BAKED_VERTEX_AO (1u << 2) // Force Flat chunk lighting (strip baked corner AO, keep tint/UV1)
#define HOST_SKIP_NATIVE_TERRAIN     (1u << 3) // Skip native RenderChunkTerrain CPU submission (GPU-driven terrain)

// Bitmask flags for BedrockHostStageStatsV3::hooksActiveMask
#define HOST_STAGE_HOOK_TERRAIN_SUBMIT (1u << 0) // RVA 0x4836390 RenderChunkTerrain submission helper
#define HOST_STAGE_HOOK_RENDER_STAGE   (1u << 1) // RVA 0x221E860 RenderStage::render
#define HOST_STAGE_HOOK_BUILD_AO       (1u << 2) // RVA 0x77E0830 RenderChunkBuilder::build_ao (standalone fallback)

typedef struct BedrockHostStageStatsV3 {
    uint32_t structSize;
    uint32_t activeSkipFlags;
    uint32_t hooksActiveMask;
    uint32_t reserved;
    uint64_t terrainBatchesSkipped;
    uint64_t shadowBatchesSkipped;
    uint64_t stageRenderCalls;
    uint64_t aoOverridesApplied;
} BedrockHostStageStatsV3;

// Bitmask flags for BedrockHostBlockTileV3::flags
#define BEDROCK_TILE_FLAG_TOP_MERS        (1u << 0)
#define BEDROCK_TILE_FLAG_SIDE_MERS       (1u << 1)
#define BEDROCK_TILE_FLAG_BOTTOM_MERS     (1u << 2)
#define BEDROCK_TILE_FLAG_TINT_TOP        (1u << 3)
#define BEDROCK_TILE_FLAG_TINT_SIDE       (1u << 4)
#define BEDROCK_TILE_FLAG_ALPHA_CUTOUT    (1u << 5)
#define BEDROCK_TILE_FLAG_ALPHA_TINT_SIDE (1u << 6) // grass_side.tga: alpha=1 grass overhang tinted, alpha=0 dirt untinted

typedef struct BedrockHostBlockTileV3 {
    uint16_t topTileId;    // 1-based slice index into shared block texture array (0 = none)
    uint16_t sideTileId;
    uint16_t bottomTileId;
    uint8_t  flags;        // BEDROCK_TILE_FLAG_*
    uint8_t  tintMode;     // 0=none, 1=grass, 2=foliage, 3=water, 4=spruce, 5=birch
} BedrockHostBlockTileV3;

typedef struct BedrockHostApiV3 {
    uint32_t structSize;
    uint32_t abiVersion;

    const BedrockHostApiV2* v2;

    // Atomically updates active CPU-side render-stage skip bitmask (HOST_SKIP_*).
    // Returns the previous bitmask.
    uint32_t (*SetPassSkipFlags)(uint32_t mask);

    // Returns the currently active HOST_SKIP_* bitmask.
    uint32_t (*GetPassSkipFlags)(void);

    // Optional per-thread shadow-pass state notification from mods hooking LevelRendererCamera::$render.
    void (*NotifyShadowPassState)(uint32_t isShadowPass);

    // Copies lock-free suppression telemetry counters into outStats. Returns 1 on success.
    int32_t (*GetSuppressedStageStats)(BedrockHostStageStatsV3* outStats);

    // Active resource-pack 16x16 RGBA8 block texture + MERS tile arrays (pinned snapshot; zero UAF on pack reload).
    // Tile 0 is solid white albedo + neutral MERS. Returns 1 on success.
    int32_t (*GetBlockTextureAtlasV3)(
        const uint8_t** outAlbedoRgba,
        const uint8_t** outMersRgba,
        uint32_t*       outTileSize,
        uint32_t*       outTileCount,
        uint32_t*       outEpoch
    );

    // Resolves exact per-face (top/side/bottom) 1-based tile indices in GetBlockTextureAtlasV3
    // from active resource-pack blocks.json + terrain_texture.json + suffix fallbacks.
    int32_t (*QueryBlockTileIdsByNameV3)(const char* fullName, BedrockHostBlockTileV3* outTile);
} BedrockHostApiV3;

typedef const BedrockHostApiV3* (*PFN_BedrockInjector_QueryHostApiV3)(uint32_t abiVersion);

#ifdef __cplusplus
}
#endif
