#pragma once

#include "lod/LodTypes.h"

#include <cstdint>

namespace bedrocklod::rhi {

/// Backend-agnostic 5-method GPU RHI seam for BedrockLOD (Phase 1C).
/// Implemented by D3D12 (Windows / Steam Deck WineGDK) and OpenGL ES 3.2 (Android / Linux mcpelauncher),
/// sharing 100% of section management, LevelDB/RAM ingestion, SQLite WAL+LZ4 caching, and greedy meshing.
enum class BackendApi : uint8_t {
    D3D12  = 0u,
    Gles32 = 1u,
};

struct LodQuadUploadBatch {
    uint64_t            sectionHash = 0ull;
    const lod::LodQuad* quads       = nullptr;
    uint32_t            quadCount   = 0u;
    uint8_t             detailLevel = 0u;
};

struct LodPassContext {
    void*       nativeCmdOrContext = nullptr; // ID3D12GraphicsCommandList* (D3D12) or EGL/GL state (GLES 3.2)
    const void* frameConstants     = nullptr; // LodFrameCBData*
    uint32_t    frameConstantsSize = 0u;
    uint32_t    frameSlot          = 0u;
    uint32_t    width              = 0u;
    uint32_t    height             = 0u;
};

struct LodCompositeContext {
    void*    nativeCmdOrContext = nullptr;
    void*    targetColor        = nullptr; // ID3D12Resource* (D3D12) or GLuint FBO/texture handle (GLES 3.2)
    void*    nativeDepth        = nullptr; // ID3D12Resource* (D3D12) or GLuint depth texture handle (GLES 3.2)
    uint32_t width              = 0u;
    uint32_t height             = 0u;
    bool     reverseZ           = false;
};

class ILodBackend {
public:
    virtual ~ILodBackend() = default;

    [[nodiscard]] virtual BackendApi Api() const noexcept = 0;
    [[nodiscard]] virtual const char* BackendName() const noexcept = 0;

    /// 1. Upload or replace greedy-meshed 12-byte LodQuads for a section in the GPU arena/SSBO.
    virtual bool UploadQuads(const LodQuadUploadBatch& batch) noexcept = 0;

    /// 2. Render amortized Tier-1 orthographic distant sun shadow map (D16).
    virtual bool RenderShadowPass(const LodPassContext& ctx) noexcept = 0;

    /// 3. Render visible LOD terrain sections (vertex-pulled 12-byte LodQuad SSBO/SRV).
    virtual bool RenderTerrainPass(const LodPassContext& ctx) noexcept = 0;

    /// 4. Composite LOD terrain behind native Minecraft chunks using hardware depth occlusion.
    virtual bool CompositeOverNative(const LodCompositeContext& ctx) noexcept = 0;

    /// 5. Resize internal color/depth targets cleanly on swapchain/surface resize.
    virtual bool Resize(uint32_t width, uint32_t height) noexcept = 0;
};

} // namespace bedrocklod::rhi
