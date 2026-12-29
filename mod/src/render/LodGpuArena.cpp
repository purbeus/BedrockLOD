#include "render/LodGpuArena.h"
#include "core/Logger.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace bedrocklod::render {
namespace {

inline uint32_t AlignUpPow2(uint32_t v, uint32_t a) noexcept {
    return (v + (a - 1u)) & ~(a - 1u);
}

inline uint32_t AlignUpMultiple32(uint32_t v, uint32_t a) noexcept {
    return ((v + a - 1u) / a) * a;
}

struct EvictRank {
    uint8_t tier = 0u; // 0=undesired, 1=behind DL2..DL3, 2=front DL2..DL3, 3=DL1, 4=DL0 / DL4..DL5 skyline
    float   dist = 0.0f;
};

EvictRank ComputeEvictRank(const lod::SectionKey& key, const ArenaEvictContext& ctx) noexcept {
    const float secBlocks = static_cast<float>(lod::kSectionGridDim << key.detailLevel);
    const float cxW       = (static_cast<float>(key.secX) + 0.5f) * secBlocks;
    const float czW       = (static_cast<float>(key.secZ) + 0.5f) * secBlocks;
    const float dx        = cxW - ctx.camX;
    const float dz        = czW - ctx.camZ;
    const float dist      = std::hypot(dx, dz);

    const bool isDesired = (ctx.desiredSet == nullptr) || (ctx.desiredSet->find(key) != ctx.desiredSet->end());
    if (!isDesired) {
        return EvictRank{ 0u, dist };
    }
    if (key.detailLevel == 0u || key.detailLevel >= 4u) {
        return EvictRank{ 4u, dist };
    }
    if (key.detailLevel == 1u) {
        return EvictRank{ 3u, dist };
    }
    const float ndot = (dist > 1e-3f) ? ((dx * ctx.fwdX + dz * ctx.fwdZ) / dist) : 1.0f;
    return EvictRank{ static_cast<uint8_t>((ndot < 0.0f) ? 1u : 2u), dist };
}

} // namespace

bool LodGpuArena::Initialize(ID3D12Device* device, bool lowVramTier) noexcept {
    Shutdown();
    if (device == nullptr) return false;

    // Exact Resource Budget targets (floored to exact multiple of sizeof(LodQuad)=12 and <= 24-bit quadOffset cap):
    //   LowVram4GB: 56 MB quad arena + 12 MB staging ring (3 MB x 4 slots -> <= 90 MB steady-state LOD VRAM, <= 96 MB soft cap)
    //   Desktop:   192 MB quad arena + 24 MB staging ring (6 MB x 4 slots)
    constexpr uint64_t kQuadStride    = sizeof(lod::LodQuad);
    constexpr uint64_t kMax24BitBytes = 0x00FFFFF0ull * kQuadStride;
    const uint64_t rawArenaBytes = lowVramTier ? (56ull * 1024ull * 1024ull) : (192ull * 1024ull * 1024ull);
    mArenaBytes        = (std::min(rawArenaBytes, kMax24BitBytes) / kQuadStride) * kQuadStride;
    mStagingSlotBytes  = lowVramTier ? (3ull * 1024ull * 1024ull)   : (6ull * 1024ull * 1024ull);
    mStagingTotalBytes = mStagingSlotBytes * kRingSlots;

    D3D12_HEAP_PROPERTIES defHp{};
    defHp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC aDesc{};
    aDesc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    aDesc.Width            = mArenaBytes;
    aDesc.Height           = 1u;
    aDesc.DepthOrArraySize = 1u;
    aDesc.MipLevels        = 1u;
    aDesc.SampleDesc.Count = 1u;
    aDesc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(
            &defHp, D3D12_HEAP_FLAG_NONE, &aDesc,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&mArenaBuffer)))) {
        return false;
    }

    D3D12_HEAP_PROPERTIES upHp{};
    upHp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC sDesc = aDesc;
    sDesc.Width = mStagingTotalBytes;
    if (FAILED(device->CreateCommittedResource(
            &upHp, D3D12_HEAP_FLAG_NONE, &sDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&mStagingBuffer)))) {
        Shutdown();
        return false;
    }
    const D3D12_RANGE emptyRead{ 0u, 0u };
    if (FAILED(mStagingBuffer->Map(0u, &emptyRead, reinterpret_cast<void**>(&mMappedStaging)))) {
        Shutdown();
        return false;
    }

    mFreeBlocks.clear();
    mFreeBlocks.push_back(FreeBlock{ 0u, static_cast<uint32_t>(mArenaBytes) });
    mInCopyDest  = false;
    mInitialized = true;
    core::LogFormat("INFO", "[LodGpuArena] Initialized (%s): arena=%lluMB staging=%lluMB",
                    lowVramTier ? "LowVram4GB" : "Desktop8GB+",
                    static_cast<unsigned long long>(mArenaBytes / (1024ull * 1024ull)),
                    static_cast<unsigned long long>(mStagingTotalBytes / (1024ull * 1024ull)));
    return true;
}

void LodGpuArena::Shutdown() noexcept {
    if (mStagingBuffer && mMappedStaging != nullptr) {
        mStagingBuffer->Unmap(0u, nullptr);
        mMappedStaging = nullptr;
    }
    mArenaBuffer.Reset();
    mStagingBuffer.Reset();
    mSlices.clear();
    mFreeBlocks.clear();
    mRetired.clear();
    mEvictedKeys.clear();
    mActiveQuads = 0u;
    mInitialized = false;
}

void LodGpuArena::ClearAllSections() noexcept {
    mSlices.clear();
    mRetired.clear();
    mEvictedKeys.clear();
    mFreeBlocks.clear();
    if (mArenaBytes > 0ull) {
        mFreeBlocks.push_back(FreeBlock{ 0u, static_cast<uint32_t>(mArenaBytes) });
    }
    mActiveQuads = 0u;
}

void LodGpuArena::DrainEvictedKeys(std::vector<lod::SectionKey>& outEvicted) noexcept {
    outEvicted.clear();
    outEvicted.swap(mEvictedKeys);
}

void LodGpuArena::BeginFrame(uint64_t frameIndex, uint64_t currentFenceValue, uint64_t completedFenceValue) noexcept {
    mCurrentSlot    = static_cast<uint32_t>(frameIndex % kRingSlots);
    mStagingCursor  = 0ull;
    mCurrentFence   = currentFenceValue;
    mCompletedFence = completedFenceValue;
    while (!mRetired.empty()) {
        const auto& rb = mRetired.front();
        const bool safeByFence = (rb.retireFence > 0ull)
            ? (mCompletedFence >= rb.retireFence)
            : (frameIndex >= rb.retireFrame + kRingSlots);
        if (!safeByFence) break;
        FreeBytes(rb.offset, rb.size);
        mRetired.pop_front();
    }
}

bool LodGpuArena::AllocBytes(uint32_t bytes, uint32_t& outOffset) noexcept {
    // Arbitrary-multiple 12-byte alignment (exact multiple of sizeof(LodQuad))
    const uint32_t req = AlignUpMultiple32(bytes, static_cast<uint32_t>(sizeof(lod::LodQuad)));
    for (size_t i = 0u; i < mFreeBlocks.size(); ++i) {
        if (mFreeBlocks[i].size >= req) {
            outOffset = mFreeBlocks[i].offset;
            mFreeBlocks[i].offset += req;
            mFreeBlocks[i].size   -= req;
            if (mFreeBlocks[i].size == 0u) {
                mFreeBlocks.erase(mFreeBlocks.begin() + static_cast<ptrdiff_t>(i));
            }
            return true;
        }
    }
    return false;
}

void LodGpuArena::FreeBytes(uint32_t offset, uint32_t size) noexcept {
    if (size == 0u) return;
    mFreeBlocks.push_back(FreeBlock{ offset, size });
    std::sort(mFreeBlocks.begin(), mFreeBlocks.end(), [](const FreeBlock& a, const FreeBlock& b) {
        return a.offset < b.offset;
    });
    std::vector<FreeBlock> merged;
    merged.reserve(mFreeBlocks.size());
    for (const auto& b : mFreeBlocks) {
        if (!merged.empty() && merged.back().offset + merged.back().size == b.offset) {
            merged.back().size += b.size;
        } else {
            merged.push_back(b);
        }
    }
    mFreeBlocks.swap(merged);
}

uint64_t LodGpuArena::FreeByteCount() const noexcept {
    uint64_t total = 0ull;
    for (const auto& b : mFreeBlocks) total += b.size;
    return total;
}

void LodGpuArena::PruneUndesiredSections(uint64_t frameIndex, const ArenaEvictContext& ctx) noexcept {
    if (!mInitialized || ctx.desiredSet == nullptr || mSlices.empty()) return;
    const uint64_t lowWater = (mArenaBytes * 25ull) / 100ull; // Keep >= 25% free headroom
    const bool underPressure = (FreeByteCount() < lowWater);
    const size_t maxEvict = underPressure ? 64u : 24u;

    std::vector<lod::SectionKey> toEvict;
    toEvict.reserve(maxEvict);
    auto isSliceGpuIdle = [&](const SectionGpuSlice& sl) noexcept -> bool {
        if (sl.lastUsedFence > 0ull && mCurrentFence > 0ull) {
            return mCompletedFence >= sl.lastUsedFence;
        }
        return sl.lastUsedFrame + kRingSlots < frameIndex;
    };
    for (const auto& [k, sl] : mSlices) {
        if (ctx.desiredSet->find(k) == ctx.desiredSet->end()) {
            // Reclaim stale/undesired slices promptly (e.g. old inner DL0 ring after render distance increase!)
            if (underPressure || isSliceGpuIdle(sl)) {
                toEvict.push_back(k);
                if (toEvict.size() >= maxEvict) break;
            }
        }
    }
    for (const auto& k : toEvict) {
        auto it = mSlices.find(k);
        if (it == mSlices.end()) continue;
        const SectionGpuSlice sl = it->second;
        mActiveQuads = (mActiveQuads >= sl.quadCount) ? (mActiveQuads - sl.quadCount) : 0u;
        // GPU-idle slices (fence completed) can be freed immediately; otherwise fence-retire safely!
        if (isSliceGpuIdle(sl)) {
            FreeBytes(sl.byteOffset, sl.byteSize);
        } else {
            mRetired.push_back(RetiredBlock{ sl.byteOffset, sl.byteSize, frameIndex, std::max(sl.lastUsedFence, mCurrentFence) });
        }
        mEvictedKeys.push_back(k);
        mSlices.erase(it);
    }
}

bool LodGpuArena::EvictLowestPrioritySection(
    uint64_t                 currentFrame,
    const lod::SectionKey&   incomingKey,
    const ArenaEvictContext& ctx,
    bool&                    outFreedImmediately
) noexcept {
    outFreedImmediately = false;
    if (mSlices.empty()) return false;

    const EvictRank incRank = ComputeEvictRank(incomingKey, ctx);
    auto bestIt = mSlices.end();
    EvictRank bestRank{ 255u, -1.0f };
    bool bestGpuIdle = false;

    for (auto it = mSlices.begin(); it != mSlices.end(); ++it) {
        const EvictRank r = ComputeEvictRank(it->first, ctx);
        // Never evict a strictly higher-priority slice (e.g. near DL0 or DL4..DL5 backdrop) for a lower-priority tile!
        if (r.tier > incRank.tier) continue;
        // Protect coarse DL4..DL5 parent fallback tiles from thrashing; allow a closer near-DL0 to evict a farther DL0.
        if (r.tier == incRank.tier && r.tier >= 4u) {
            if (it->first.detailLevel >= 4u || incomingKey.detailLevel != 0u || r.dist <= incRank.dist + 64.0f) {
                continue;
            }
        }

        const bool gpuIdle = (it->second.lastUsedFence > 0ull && mCurrentFence > 0ull)
            ? (mCompletedFence >= it->second.lastUsedFence)
            : (it->second.lastUsedFrame + kRingSlots < currentFrame);
        bool better = false;
        if (bestIt == mSlices.end()) {
            better = true;
        } else if (r.tier != bestRank.tier) {
            better = (r.tier < bestRank.tier); // Evict undesired first, then behind-camera, then far in-front
        } else if (gpuIdle != bestGpuIdle) {
            better = gpuIdle; // Strongly prefer 100% GPU-idle slices (reclaimable immediately without 3-frame wait!)
        } else {
            better = (r.dist > bestRank.dist); // Farthest first within same tier
        }
        if (better) {
            bestIt      = it;
            bestRank    = r;
            bestGpuIdle = gpuIdle;
        }
    }

    if (bestIt == mSlices.end()) return false;
    const SectionGpuSlice victim = bestIt->second;
    mActiveQuads = (mActiveQuads >= victim.quadCount) ? (mActiveQuads - victim.quadCount) : 0u;
    if (bestGpuIdle) {
        FreeBytes(victim.byteOffset, victim.byteSize);
        outFreedImmediately = true;
    } else {
        mRetired.push_back(RetiredBlock{ victim.byteOffset, victim.byteSize, currentFrame, std::max(victim.lastUsedFence, mCurrentFence) });
        outFreedImmediately = false;
    }
    mEvictedKeys.push_back(victim.key);
    mSlices.erase(bestIt);
    return true;
}

bool LodGpuArena::UploadSection(
    ID3D12GraphicsCommandList*       cmdList,
    const lod::SectionKey&           key,
    const std::vector<lod::LodQuad>& quads,
    uint64_t                         frameIndex,
    const ArenaEvictContext&         ctx
) noexcept {
    if (!mInitialized || cmdList == nullptr || quads.empty()) return false;
    const uint32_t rawBytes    = static_cast<uint32_t>(quads.size() * sizeof(lod::LodQuad));
    const uint32_t allocSz     = AlignUpMultiple32(rawBytes, static_cast<uint32_t>(sizeof(lod::LodQuad)));
    const uint32_t stagedBytes = AlignUpPow2(rawBytes, 16u);

    // Enforce per-frame upload staging cap (< 0.5 ms budget)
    if (mStagingCursor + stagedBytes > mStagingSlotBytes) return false;

    // Allocate destination BEFORE retiring any existing slice for `key` so a deferred-eviction retry
    // NEVER leaves a 1-frame hole or triggers a coarse DL1/DL2 parent flash!
    uint32_t dstOff = 0u;
    uint32_t deferredEvictions = 0u;
    uint32_t immediateEvictions = 0u;
    while (!AllocBytes(allocSz, dstOff)) {
        bool freedNow = false;
        if (!EvictLowestPrioritySection(frameIndex, key, ctx, freedNow)) {
            return false;
        }
        if (freedNow) {
            if (++immediateEvictions >= 64u) return false;
        } else {
            // Cap deferred (in-flight) evictions per failed upload so we NEVER cascade-evict the whole arena
            // while waiting kRingSlots frames for mRetired memory to recycle!
            if (++deferredEvictions >= 2u) return false;
        }
    }
    if ((dstOff % static_cast<uint32_t>(sizeof(lod::LodQuad))) != 0u) {
        core::LogFormat("ERROR", "[LodGpuArena] Misaligned dstOff=%u (not multiple of 12)!", dstOff);
        FreeBytes(dstOff, allocSz);
        return false;
    }

    // New allocation succeeded: now safely retire old slice if replacing (free immediately if GPU-idle)
    if (auto it = mSlices.find(key); it != mSlices.end()) {
        const SectionGpuSlice oldSl = it->second;
        mActiveQuads = (mActiveQuads >= oldSl.quadCount) ? (mActiveQuads - oldSl.quadCount) : 0u;
        const bool oldIdle = (oldSl.lastUsedFence > 0ull && mCurrentFence > 0ull)
            ? (mCompletedFence >= oldSl.lastUsedFence)
            : (oldSl.lastUsedFrame + kRingSlots < frameIndex);
        if (oldIdle) {
            FreeBytes(oldSl.byteOffset, oldSl.byteSize);
        } else {
            mRetired.push_back(RetiredBlock{ oldSl.byteOffset, oldSl.byteSize, frameIndex, std::max(oldSl.lastUsedFence, mCurrentFence) });
        }
        mSlices.erase(it);
    }

    if (!mInCopyDest) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource   = mArenaBuffer.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        cmdList->ResourceBarrier(1u, &b);
        mInCopyDest = true;
    }

    // Compute tight world-Y bounds [minY, maxY] from packed quads for exact 3D frustum culling (L1-hot pre-memcpy pass)
    int32_t loY = 1024;
    int32_t hiY = -128;
    for (const auto& q : quads) {
        const int32_t  yTop    = static_cast<int32_t>((q.word0 >> 12u) & 1023u) + lod::kWorldMinY;
        const uint32_t faceDir = (q.word0 >> 28u) & 7u;
        const int32_t  yBot    = (faceDir >= 2u) ? (yTop - static_cast<int32_t>((q.word1 & 1023u) + 1u)) : yTop;
        if (yBot < loY) loY = yBot;
        if (yTop > hiY) hiY = yTop;
    }
    if (loY > hiY) { loY = -64; hiY = 320; }

    const uint64_t stageOff = static_cast<uint64_t>(mCurrentSlot) * mStagingSlotBytes + mStagingCursor;
    std::memcpy(mMappedStaging + stageOff, quads.data(), rawBytes);
    cmdList->CopyBufferRegion(mArenaBuffer.Get(), dstOff, mStagingBuffer.Get(), stageOff, rawBytes);
    mStagingCursor += stagedBytes;

    SectionGpuSlice sl{};
    sl.key           = key;
    sl.quadOffset    = dstOff / static_cast<uint32_t>(sizeof(lod::LodQuad));
    sl.quadCount     = static_cast<uint32_t>(quads.size());
    sl.byteOffset    = dstOff;
    sl.byteSize      = allocSz;
    sl.minY          = static_cast<int16_t>(std::clamp(loY - 4, -128, 1024));
    sl.maxY          = static_cast<int16_t>(std::clamp(hiY + 4, -128, 1024));
    sl.blockStep     = 1u << key.detailLevel;
    sl.originX       = key.secX * (static_cast<int32_t>(lod::kSectionGridDim) << key.detailLevel);
    sl.originZ       = key.secZ * (static_cast<int32_t>(lod::kSectionGridDim) << key.detailLevel);
    sl.lastUsedFrame = frameIndex;
    sl.lastUsedFence = mCurrentFence;
    mSlices[key]     = sl;
    mActiveQuads    += sl.quadCount;
    return true;
}

void LodGpuArena::TransitionForRead(ID3D12GraphicsCommandList* cmdList) noexcept {
    if (!mInCopyDest || cmdList == nullptr || !mArenaBuffer) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = mArenaBuffer.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    cmdList->ResourceBarrier(1u, &b);
    mInCopyDest = false;
}

const SectionGpuSlice* LodGpuArena::FindSlice(const lod::SectionKey& key, uint64_t frameIndex) noexcept {
    auto it = mSlices.find(key);
    if (it == mSlices.end()) return nullptr;
    it->second.lastUsedFrame = frameIndex;
    it->second.lastUsedFence = mCurrentFence;
    return &it->second;
}

} // namespace bedrocklod::render
