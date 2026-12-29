#pragma once

#include "lod/LodTypes.h"

#include <cstdint>
#include <d3d12.h>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <wrl/client.h>

namespace bedrocklod::render {

struct SectionGpuSlice {
    lod::SectionKey key{};
    uint32_t   quadOffset  = 0u;
    uint32_t   quadCount   = 0u;
    uint32_t   byteOffset  = 0u;
    uint32_t   byteSize    = 0u;
    int32_t    originX     = 0;
    int32_t    originZ     = 0;
    int16_t    minY        = -64;
    int16_t    maxY        = 320;
    uint32_t   blockStep     = 1u;
    uint64_t   lastUsedFrame = 0ull;
    uint64_t   lastUsedFence = 0ull;
};

struct ArenaEvictContext {
    float camX         = 0.0f;
    float camZ         = 0.0f;
    float fwdX         = 0.0f;
    float fwdZ         = -1.0f;
    float nativeBlocks = 256.0f;
    const std::unordered_set<lod::SectionKey, lod::SectionKeyHash>* desiredSet = nullptr;
};

// Suballocated GPU Quad Arena (64 MB on LowVram4GB, 192 MB on Desktop) + 3-frame upload ring.
class LodGpuArena {
public:
    bool Initialize(ID3D12Device* device, bool lowVramTier) noexcept;
    void Shutdown() noexcept;

    void BeginFrame(uint64_t frameIndex, uint64_t currentFenceValue = 0ull, uint64_t completedFenceValue = 0ull) noexcept;
    // Proactively reclaims GPU-idle / retires undesired slices when arena free bytes drop below 15%.
    void PruneUndesiredSections(uint64_t frameIndex, const ArenaEvictContext& ctx) noexcept;
    bool UploadSection(
        ID3D12GraphicsCommandList*       cmdList,
        const lod::SectionKey&           key,
        const std::vector<lod::LodQuad>& quads,
        uint64_t                         frameIndex,
        const ArenaEvictContext&         ctx
    ) noexcept;
    void TransitionForRead(ID3D12GraphicsCommandList* cmdList) noexcept;
    void ClearAllSections() noexcept;

    [[nodiscard]] ID3D12Resource* QuadBuffer() const noexcept { return mArenaBuffer.Get(); }
    [[nodiscard]] uint32_t MaxQuadCapacity() const noexcept { return static_cast<uint32_t>(mArenaBytes / sizeof(lod::LodQuad)); }
    [[nodiscard]] uint64_t ArenaBytes() const noexcept { return mArenaBytes; }
    [[nodiscard]] uint64_t StagingBytes() const noexcept { return mStagingTotalBytes; }
    [[nodiscard]] uint32_t ActiveQuadCount() const noexcept { return mActiveQuads; }
    [[nodiscard]] uint64_t FreeByteCount() const noexcept;
    [[nodiscard]] const SectionGpuSlice* FindSlice(const lod::SectionKey& key, uint64_t frameIndex) noexcept;
    void DrainEvictedKeys(std::vector<lod::SectionKey>& outEvicted) noexcept;

private:
    struct FreeBlock { uint32_t offset; uint32_t size; };
    struct RetiredBlock { uint32_t offset; uint32_t size; uint64_t retireFrame; uint64_t retireFence; };

    bool AllocBytes(uint32_t bytes, uint32_t& outOffset) noexcept;
    void FreeBytes(uint32_t offset, uint32_t size) noexcept;
    bool EvictLowestPrioritySection(
        uint64_t                 currentFrame,
        const lod::SectionKey&   incomingKey,
        const ArenaEvictContext& ctx,
        bool&                    outFreedImmediately
    ) noexcept;

    static constexpr uint32_t kRingSlots = 4u;

    Microsoft::WRL::ComPtr<ID3D12Resource> mArenaBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> mStagingBuffer;
    uint8_t*                               mMappedStaging = nullptr;

    uint64_t mArenaBytes        = 0ull;
    uint64_t mStagingSlotBytes  = 0ull;
    uint64_t mStagingTotalBytes = 0ull;
    uint64_t mStagingCursor     = 0ull;
    uint64_t mCurrentFence      = 0ull;
    uint64_t mCompletedFence    = 0ull;
    uint32_t mCurrentSlot       = 0u;
    uint32_t mActiveQuads       = 0u;
    bool     mInCopyDest        = false;
    bool     mInitialized       = false;

    std::vector<FreeBlock>                                     mFreeBlocks;
    std::deque<RetiredBlock>                                   mRetired;
    std::vector<lod::SectionKey>                               mEvictedKeys;
    std::unordered_map<lod::SectionKey, SectionGpuSlice, lod::SectionKeyHash> mSlices;
};

} // namespace bedrocklod::render
