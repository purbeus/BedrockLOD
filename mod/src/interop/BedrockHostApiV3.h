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
} BedrockHostApiV3;

typedef const BedrockHostApiV3* (*PFN_BedrockInjector_QueryHostApiV3)(uint32_t abiVersion);

#ifdef __cplusplus
}
#endif
