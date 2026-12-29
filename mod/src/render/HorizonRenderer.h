#pragma once

#include "core/Settings.h"
#include "interop/BedrockModInteropV1.h"
#include "lod/LodManager.h"
#include "render/LodGpuArena.h"

#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <wrl/client.h>

namespace bedrocklod::render {

struct alignas(16) LodFrameCBData {
    float    viewProj[16];
    float    sunViewProj[16];
    float    camPos[4];
    float    sunDir[4];
    float    sunRadiance[4];
    float    skyZenith[4];
    float    skyHorizon[4];
    float    shadowParams[4];
    float    clipmapParams[4];
    uint32_t flagsAndDim[4];
    float    cloudParams[4];    // x=windOffX, y=windOffZ, z=cloudScale, w=cloudCoverage
    float    visualParamsA[4];  // x=animTimeSec, y=cloudShadowStrength, z=curvatureCoeff, w=biomeHumidity
    uint32_t visualFlags[4];    // x=LOD_VFLAG_*, y=packGrassShift, z=packFoliageShift, w=0
    float    shadowOrigin[4];     // xyz=mLastShadowCam locked to sunViewProj, w=0
    int32_t  nativeMaskParams[4]; // x=originChunkX, y=originChunkZ, z=maskDim(128), w=valid(1/0)
    float    interopScaleParams[4]; // x=lodRadianceScale, y=nightRadianceScale, z=waterReflExposure, w=cloudAltitudeBlocks
};
static_assert(sizeof(LodFrameCBData) == 352u, "LodFrameCBData must be 352 bytes");

// Reverse-Z LOD Terrain Renderer + 2-Tier Distant Simple Shadows (D16 Shadow Map + 512^2 R16 Heightfield Clipmap)
// + Standalone Vibrant Visuals CMD[70] Composite Pass + Live Telemetry.
class HorizonRenderer {
public:
    static HorizonRenderer& Instance() noexcept;

    bool Initialize(ID3D12Device* device, ID3D12CommandQueue* queue, uint32_t hostVramTierHint = 0u) noexcept;
    void OnBeforeResize() noexcept;
    void Shutdown(bool processTerminating) noexcept;

    void UpdateFrameInput(const BedrockLodFrameInputV1& input) noexcept;
    void OnWorldReset(int32_t newDimId) noexcept;
    void SetSwapchainSize(uint32_t w, uint32_t h) noexcept {
        mSwapW.store(w, std::memory_order_relaxed);
        mSwapH.store(h, std::memory_order_relaxed);
    }

    // Interop / Shared render path: renders offscreen Reverse-Z LOD color + linear depth + amortized distant shadows.
    bool RecordLodPasses(
        ID3D12Device*                    device,
        ID3D12GraphicsCommandList*       cmdList,
        const BedrockLodRenderContextV1& ctx,
        BedrockLodOutputsV1&             out,
        bool                             vibrantPtInterop,
        bool*                            outRecordedGpuWork = nullptr
    ) noexcept;

    // Standalone VV mode: composites offscreen LOD outputs directly into deferredHdr (R11G11B10_FLOAT UAV/RT).
    void RecordStandaloneComposite(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource*            deferredHdr,
        D3D12_RESOURCE_STATES      deferredHdrState,
        ID3D12Resource*            nativeDepth,
        D3D12_RESOURCE_STATES      nativeDepthState,
        uint32_t                   width,
        uint32_t                   height
    ) noexcept;

    // Shared UI drawer usable from both VibrantPT's ImGui host (F8 tab / F9 window) and Standalone F9 overlay!
    void DrawSettingsUi(const BedrockLodUiApiV1* ui) noexcept;

private:
    HorizonRenderer() = default;

    bool InitializeLocked(ID3D12Device* device, ID3D12CommandQueue* queue, uint32_t hostVramTierHint) noexcept;
    bool EnsurePipelines(ID3D12Device* device) noexcept;
    bool RecreateTerrainPso(ID3D12Device* device) noexcept;
    bool EnsureRenderTargets(ID3D12Device* device, uint32_t w, uint32_t h) noexcept;
    bool EnsureShadowAndClipmap(ID3D12Device* device, bool lowVram) noexcept;
    void DrainQueueIdle() noexcept;
    bool ReallocateForTier(ID3D12Device* device, bool lowVram) noexcept;
    void BuildReverseZViewProj(const BedrockLodFrameInputV1& in, float zNear, float zFar, float out16[16]) const noexcept;
    void BuildTexelSnappedSunVP(const float camPos[3], const float sunDir[3], float radiusBlocks, uint32_t mapRes, float out16[16]) const noexcept;
    void SplatSectionHeightmap(
        const lod::SectionKey& key,
        const uint16_t         maxH[lod::kSectionColumns],
        const uint32_t         topCol[lod::kSectionColumns]
    ) noexcept;
    bool UploadHeightClipmapIfDirty(ID3D12GraphicsCommandList* cmdList) noexcept;
    bool UpdateAndUploadNativeChunkMask(ID3D12GraphicsCommandList* cmdList, float nativeBlocks) noexcept;
    bool BuildGpuNativeChunkMask(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList, const BedrockLodRenderContextV1& ctx, uint32_t slot) noexcept;
    void QueryCachedDxgiVram(ID3D12Device* dev, uint64_t& outDedicatedBytes, uint32_t& outUsedMb, uint32_t& outBudgetMb) noexcept;
    void EnsureTimestampResources(ID3D12Device* device, ID3D12CommandQueue* queue) noexcept;
    void BakeStaticSrvsForSlot(ID3D12Device* device, uint32_t slot) noexcept;

    static constexpr uint32_t kFrameSlots     = 4u;
    static constexpr uint32_t kHeightClipDim  = 1024u;
    static constexpr uint32_t kNativeMaskDim  = 128u;
    static constexpr uint32_t kTsQueriesPerSlot = 2u;

    std::mutex               mMutex;
    ID3D12Device*            mDevice = nullptr;
    ID3D12CommandQueue*      mQueue  = nullptr;
    bool                     mInitialized = false;
    bool                     mLowVramTier = false;
    bool                     mAllocatedLowVramTier = false;
    uint64_t                 mDedicatedVramBytes = 0ull;
    uint32_t                 mHostVramTierHint   = 0u;
    uint64_t                 mFrameCounter       = 0ull;

    BedrockLodFrameInputV1   mFrameIn{};
    bool                     mHasFrameIn = false;
    uint32_t                 mPackGrassShiftRgb24   = 0u;
    uint32_t                 mPackFoliageShiftRgb24 = 0u;
    std::atomic<bool>        mPendingArenaClear{ false };

    LodGpuArena              mArena;
    Microsoft::WRL::ComPtr<ID3D12Fence> mArenaFence;
    uint64_t                            mArenaFenceVal = 0ull;

    Microsoft::WRL::ComPtr<ID3D12RootSignature>  mGfxRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>  mTerrainPso;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>  mShadowPso;
    Microsoft::WRL::ComPtr<ID3D12RootSignature>  mCompRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>  mCompPso;
    Microsoft::WRL::ComPtr<ID3D12RootSignature>  mMaskBuildRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>  mMaskClearPso;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>  mMaskStampPso;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mSrvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mRtvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mDsvHeap;
    uint32_t                                     mSrvStep = 0u;
    uint32_t                                     mRtvStep = 0u;
    uint32_t                                     mDsvStep = 0u;

    Microsoft::WRL::ComPtr<ID3D12Resource>       mCbUpload;
    uint8_t*                                     mMappedCb = nullptr;

    // Sized screen targets
    uint32_t                                     mOutW = 0u;
    uint32_t                                     mOutH = 0u;
    std::atomic<uint32_t>                        mSwapW{ 0u };
    std::atomic<uint32_t>                        mSwapH{ 0u };
    DXGI_FORMAT                                  mColorFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
    Microsoft::WRL::ComPtr<ID3D12Resource>       mLodColor;       // State: NON_PIXEL_SHADER_RESOURCE
    Microsoft::WRL::ComPtr<ID3D12Resource>       mLodLinearDepth; // R32_FLOAT, State: NON_PIXEL_SHADER_RESOURCE
    Microsoft::WRL::ComPtr<ID3D12Resource>       mLodReverseZ;    // D32_FLOAT, State: DEPTH_WRITE

    // Tier 1 Distant Sun Shadow Map (D16_UNORM: 1024^2 on 4GB, 2048^2 on Desktop)
    uint32_t                                     mShadowMapRes    = 1024u;
    float                                        mShadowRadius    = 1280.0f;
    Microsoft::WRL::ComPtr<ID3D12Resource>       mShadowMap;      // State: PIXEL_SHADER_RESOURCE
    float                                        mLastShadowCam[3]{ 1e9f, 0.0f, 1e9f };
    float                                        mLastShadowSun[3]{ 0.0f, 1.0f, 0.0f };
    float                                        mCachedSunVP[16]{};
    std::atomic<bool>                            mShadowDirty{ true };
    uint32_t                                     mShadowPendingUploads = 0u;
    uint64_t                                     mLastShadowRefreshMs  = 0ull;
    uint64_t                                     mLastShadowLogMs      = 0ull;

    // Tier 2 Horizon-Wide Macro Heightfield + Top-Color Clipmaps (512x512 R16_UNORM 0.5 MB + RGBA8_UNORM 1.0 MB)
    Microsoft::WRL::ComPtr<ID3D12Resource>       mHeightClipTex;    // State: PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE
    Microsoft::WRL::ComPtr<ID3D12Resource>       mHeightClipUpload;
    uint8_t*                                     mMappedHeightClip = nullptr;
    std::vector<uint16_t>                        mHeightClipCpu;    // 512x512 biased height (0..65535 -> 0..1023)
    Microsoft::WRL::ComPtr<ID3D12Resource>       mColorClipTex;     // State: PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE
    Microsoft::WRL::ComPtr<ID3D12Resource>       mColorClipUpload;
    uint8_t*                                     mMappedColorClip  = nullptr;
    std::vector<uint32_t>                        mColorClipCpu;     // 512x512 packed RGBA8888 top surface color
    std::vector<uint8_t>                         mClipDetailCpu;    // 512x512 finest detailLevel written (255=empty)
    float                                        mClipOriginX = -2048.0f;
    float                                        mClipOriginZ = -2048.0f;
    float                                        mClipSizeBlocks = 4096.0f;
    bool                                         mHeightClipDirty = true;
    bool                                         mHeightClipOriginShifted = false;
    uint64_t                                     mLastClipUploadFrame = 0ull;

    // 64 KB Per-Chunk/Per-Subchunk Native Chunk Mask:
    //   mNativeMaskTex    = CPU-uploaded BedrockInjector near-camera host-loaded mask (t2 in CS)
    //   mGpuNativeMaskTex = GPU-exact live depth-stamped rendered-subchunk mask (u0 in CS, t4 in PSLodTerrain)
    Microsoft::WRL::ComPtr<ID3D12Resource>       mNativeMaskTex;
    Microsoft::WRL::ComPtr<ID3D12Resource>       mNativeMaskUpload;
    Microsoft::WRL::ComPtr<ID3D12Resource>       mGpuNativeMaskTex;
    uint8_t*                                     mMappedNativeMask = nullptr;
    std::vector<uint32_t>                        mNativeMaskCpu;
    int32_t                                      mNativeMaskOriginX = 0;
    int32_t                                      mNativeMaskOriginZ = 0;
    uint64_t                                     mLastMaskUploadFrame = 0ull;
    bool                                         mGpuMaskBuiltThisFrame = false;

    struct DrawItem {
        const SectionGpuSlice* slice            = nullptr;
        uint32_t               coveredChildMask = 0u; // 4-bit quadrant cull mask (0..15)
        bool                   isFallback       = false;
    };

    // Cached DXGI adapter (avoids recreating IDXGIFactory4 every 32 frames)
    Microsoft::WRL::ComPtr<IDXGIAdapter3>        mCachedAdapter;
    LUID                                         mCachedAdapterLuid{};

    // 8-query (4 slots x 2) GPU timestamp ring for real lodGpuMs telemetry
    Microsoft::WRL::ComPtr<ID3D12QueryHeap>      mTsQueryHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource>       mTsReadback;
    UINT64                                       mGpuTsFreq = 0ull;
    bool                                         mTsSlotValid[kFrameSlots]{};
    double                                       mSmoothedGpuMs = 0.0;

    // Static SRV cache tracking (0 CreateShaderResourceView calls per steady frame!)
    uint64_t                                     mStaticSrvEpoch = 1ull;
    uint64_t                                     mBakedSrvEpoch[kFrameSlots]{};

    // Persistent scratch containers (0 per-frame heap allocations!)
    std::vector<lod::ReadySectionUpload>         mPendingUploadsScratch;
    std::vector<lod::SectionKey>                 mDesiredKeysScratch;
    std::unordered_set<lod::SectionKey, lod::SectionKeyHash>                    mDesiredSetScratch;
    std::vector<lod::SectionKey>                                                mEvictedKeysScratch;
    std::unordered_map<lod::SectionKey, const SectionGpuSlice*, lod::SectionKeyHash> mResidentDesiredScratch;
    std::vector<lod::SectionKey>                                                mMissingDesiredScratch;
    std::unordered_set<lod::SectionKey, lod::SectionKeyHash>                    mFullyCoveredScratch;
    std::unordered_set<lod::SectionKey, lod::SectionKeyHash>                    mCandidateParentsScratch;
    std::unordered_map<lod::SectionKey, DrawItem, lod::SectionKeyHash>          mDrawMapScratch;
    std::vector<DrawItem>                                                       mDrawListScratch;
    uint64_t                                     mLastStatsLogMs = 0ull;
};

} // namespace bedrocklod::render
