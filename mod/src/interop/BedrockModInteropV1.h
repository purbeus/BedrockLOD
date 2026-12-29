#pragma once

// Shared Pure-C Interop ABI v1 between VibrantPT.dll (host) and BedrockLOD.dll (provider).
// Mirrored identically in:
//   - VibrantPT/mod/src/interop/BedrockModInteropV1.h
//   - BedrockLOD/mod/src/interop/BedrockModInteropV1.h

#include <stdint.h>

#ifdef __cplusplus
struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
extern "C" {
#else
typedef struct ID3D12Device ID3D12Device;
typedef struct ID3D12CommandQueue ID3D12CommandQueue;
typedef struct ID3D12GraphicsCommandList ID3D12GraphicsCommandList;
typedef struct ID3D12Resource ID3D12Resource;
#endif

#define BEDROCK_MOD_INTEROP_ABI_V1 1u
#define BEDROCK_MOD_INTEROP_ABI_V2 2u

// Minimal C-ABI UI emitter so BedrockLOD draws inside VibrantPT's single ImGui DX12 context
// without any cross-DLL ImGuiContext / CRT allocator coupling.
typedef struct BedrockLodUiApiV1 {
    uint32_t structSize;
    uint32_t abiVersion;
    void (*Text)(const char* text);
    void (*TextColored)(float r, float g, float b, float a, const char* text);
    void (*TextDisabled)(const char* text);
    void (*Separator)(void);
    void (*SameLine)(void);
    void (*ProgressBar)(float fraction, const char* overlay);
    int  (*Checkbox)(const char* label, int* v);
    int  (*SliderInt)(const char* label, int* v, int vMin, int vMax);
    int  (*SliderFloat)(const char* label, float* v, float vMin, float vMax, const char* fmt);
    int  (*Combo)(const char* label, int* currentItem, const char* const* items, int itemsCount);
    int  (*Button)(const char* label);
    int  (*CollapsingHeader)(const char* label); // Guarded by structSize
} BedrockLodUiApiV1;

// Bitflags for BedrockLodFrameInputV1::visualFlags
#define BEDROCK_LOD_VFLAG_CLOUD_SHADOWS       (1u << 0)
#define BEDROCK_LOD_VFLAG_DITHER_TRACER       (1u << 1)
#define BEDROCK_LOD_VFLAG_PHYSICAL_ATMOSPHERE (1u << 2)
#define BEDROCK_LOD_VFLAG_VALLEY_MIST         (1u << 3)
#define BEDROCK_LOD_VFLAG_ALPENGLOW           (1u << 4)
#define BEDROCK_LOD_VFLAG_WATER_REFLECTIONS   (1u << 5)

typedef struct BedrockLodFrameInputV1 {
    uint32_t structSize;
    uint32_t abiVersion;

    float    viewMatrix[16];           // Unjittered row-major view matrix
    float    projMatrixUnjittered[16]; // Unjittered row-major projection matrix
    float    cameraPos[3];
    float    nearPlane;
    float    farPlane;
    float    fovRadians;
    float    aspectRatio;
    uint32_t depthInverted;

    int32_t  dimensionId;              // 0=Overworld, 1=Nether, 2=End
    float    sunDir[3];
    float    sunRadiance[3];
    float    sunElevationSin;
    float    skyZenith[3];
    float    skyHorizon[3];
    float    fogColor[3];
    float    timeOfDayNorm;
    float    rainLevel;
    float    thunderLevel;

    float    detectedNativeRenderDistBlocks;
    uint32_t vramTier;                 // 0=Desktop (8GB+), 1=LowVram4GB (<=5120 MB)
    float    preExposure;
    uint32_t frameIndex;
    float    frameTimeSec;
    uint32_t bypassToNativeVv;

    // Extended atmosphere & cloud synchronization (guarded by structSize)
    float    cloudWindOffsetX;
    float    cloudWindOffsetZ;
    float    cloudScale;
    float    cloudCoverage;
    float    cloudShadowStrength;
    float    animTimeSec;
    float    biomeHumidity;
    uint32_t visualFlags;              // BEDROCK_LOD_VFLAG_*

    // BedrockModInteropV2 explicit pack-shift & radiance/atmosphere sync (guarded by structSize)
    uint32_t packGrassShiftRgb24;      // 0x00RRGGBB active-pack grass shift (updated every frame, zero bit-smuggling)
    uint32_t packFoliageShiftRgb24;    // 0x00RRGGBB active-pack foliage shift (updated every frame)
    float    lodRadianceScale;         // Explicit daytime linear HDR scale (e.g. 0.37 in VibrantPT interop)
    float    nightRadianceScale;       // Explicit moonlight/night linear scale (1.0 in VibrantPT interop)
    float    waterReflExposure;        // Explicit water sky/cloud reflection exposure (1.0 in VibrantPT interop)
    float    cloudAltitudeBlocks;      // Exact lower cloud deck altitude (192.0 in VibrantPT)
} BedrockLodFrameInputV1;

typedef struct BedrockLodRenderContextV1 {
    uint32_t        structSize;
    uint32_t        abiVersion;
    uint32_t        outputWidth;
    uint32_t        outputHeight;
    uint32_t        frameIndex;
    uint32_t        d3d12YDown;
    uint32_t        inNativeVvBypass;
    ID3D12Resource* nativeOpaqueDepth;
    ID3D12Resource* nativeTranslucentDepth;
    ID3D12Resource* nativeHandDepth;
} BedrockLodRenderContextV1;

typedef struct BedrockLodOutputsV1 {
    uint32_t        structSize;
    uint32_t        abiVersion;
    ID3D12Resource* lodColor;          // Linear HDR R11G11B10_FLOAT or R16G16B16A16_FLOAT (state: NON_PIXEL_SHADER_RESOURCE)
    ID3D12Resource* lodLinearDepth;    // R32_FLOAT linear distance in blocks (0 = no LOD hit; state: NON_PIXEL_SHADER_RESOURCE)
    float           fadeStartBlocks;
    float           fadeEndBlocks;
    float           maxLodDistBlocks;
    float           fogColor[3];
    float           fogDensity;
    uint32_t        hasValidOutput;

    // Extended world-space clipmap & Tier-1 shadow exports for VibrantPT water reflections,
    // distant shadows on native chunks, and volumetric LOD godrays (guarded by structSize).
    // All 3 textures are left in PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE after RecordLodPasses.
    ID3D12Resource* heightClipmapTex;    // 512x512 R16_UNORM
    ID3D12Resource* colorClipmapTex;     // 512x512 R8G8B8A8_UNORM (RGB=top surface, A=hint)
    ID3D12Resource* distantShadowMapTex; // R16_TYPELESS / D16_UNORM
    float           clipOriginX;
    float           clipOriginZ;
    float           clipSizeBlocks;
    float           shadowRadiusBlocks;
    float           sunViewProj[16];     // Row-major shadow-origin-relative world -> ortho shadow NDC
    float           shadowOrigin[3];     // World-space origin (mLastShadowCam) locked to sunViewProj (guarded by structSize)
} BedrockLodOutputsV1;

// Flags for BedrockLodLiveColV1::solidFlags
#define BEDROCK_LOD_LIVE_COL_FLAG_SOLID           (1u << 0)
#define BEDROCK_LOD_LIVE_COL_FLAG_WATER           (1u << 1)
#define BEDROCK_LOD_LIVE_COL_FLAG_FOLIAGE         (1u << 2)
#define BEDROCK_LOD_LIVE_COL_FLAG_DIRECT_EMISSIVE (1u << 3)
#define BEDROCK_LOD_LIVE_COL_FLAG_COOL_LIGHT      (1u << 4)
#define BEDROCK_LOD_LIVE_COL_FLAG_GRASS_SIDE      (1u << 5)

#define BEDROCK_LOD_LIVE_MAX_SPANS 1536u

typedef struct BedrockLodLiveSpanV1 {
    int16_t  yBottom;     // Inclusive bottom world Y (yBottom <= yTop; anchored to -64 for grounded foundation!)
    int16_t  yTop;        // Inclusive top world Y
    uint32_t rgb24;       // 0x00RRGGBB active pack + biome-tinted albedo
    uint8_t  flags;       // BEDROCK_LOD_LIVE_COL_FLAG_* (SOLID | WATER | FOLIAGE | EMISSIVE | COOL_LIGHT)
    uint8_t  blockLight4; // 0..15
    uint8_t  meta7;       // waterDepth (0..127) or grass-side hint (1..2)
    uint8_t  reserved;    // waterTintIdx (0..11) for water spans
} BedrockLodLiveSpanV1;   // 12 bytes exact

typedef struct BedrockLodLiveChunkV1 {
    uint32_t             structSize;
    int32_t              chunkX;
    int32_t              chunkZ;
    int32_t              dimId;
    uint32_t             subchunkMask;   // 24-bit mask of populated subchunks (cy = -4..19)
    uint32_t             spanCount;      // <= BEDROCK_LOD_LIVE_MAX_SPANS
    uint16_t             colOffsets[257];// prefix offsets into spans[] (z * 16 + x)
    uint16_t             _pad0;
    BedrockLodLiveSpanV1 spans[BEDROCK_LOD_LIVE_MAX_SPANS];
} BedrockLodLiveChunkV1;

typedef struct BedrockLodProviderV1 {
    uint32_t structSize;
    uint32_t abiVersion;
    void*    userData;

    void (*OnDeviceReady)(void* userData, ID3D12Device* device, ID3D12CommandQueue* queue);
    void (*OnCameraAndEnv)(void* userData, const BedrockLodFrameInputV1* input);
    void (*OnChunkBuilt)(void* userData, int32_t cx, int32_t cy, int32_t cz, void* chunkSource);
    void (*OnBlockChanged)(void* userData, int32_t bx, int32_t by, int32_t bz, void* chunkSource);
    void (*OnWorldReset)(void* userData, int32_t newDimensionId);
    void (*RecordLodPasses)(
        void*                            userData,
        ID3D12Device*                    device,
        ID3D12GraphicsCommandList*       cmdList,
        const BedrockLodRenderContextV1* ctx,
        BedrockLodOutputsV1*             out
    );
    void (*OnDrawImGuiSection)(void* userData, const BedrockLodUiApiV1* ui);
    void (*OnBeforeResize)(void* userData);
    void (*OnShutdown)(void* userData, uint32_t processTerminating);
    void (*OnLiveChunkSnapshot)(const BedrockLodLiveChunkV1* snapshot); // Nullable; guarded by structSize
} BedrockLodProviderV1;

typedef struct VibrantPtInteropHostV1 {
    uint32_t structSize;
    uint32_t abiVersion;
    uint32_t (*IsHostReady)(void);
    int      (*RegisterLodProvider)(const BedrockLodProviderV1* provider);
    void     (*UnregisterLodProvider)(const BedrockLodProviderV1* provider);
    ID3D12Device*       (*GetDevice)(void);
    ID3D12CommandQueue* (*GetCommandQueue)(void);
    uint32_t (*GetVramTier)(void);     // 0=Desktop, 1=LowVram4GB
} VibrantPtInteropHostV1;

typedef const VibrantPtInteropHostV1* (*PFN_VibrantPT_QueryInteropV1)(uint32_t requestedAbiVersion);

#ifdef __cplusplus
} // extern "C"
#endif
