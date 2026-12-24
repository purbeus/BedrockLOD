#include "render/LodGpuArena.h"
#include "core/Logger.h"

#include <algorithm>
#include <cstring>

namespace bedrocklod::render {
namespace {

inline uint32_t AlignUpPow2(uint32_t v, uint32_t a) noexcept {
    return (v + (a - 1u)) & ~(a - 1u);
}

inline uint32_t AlignUpMultiple32(uint32_t v, uint32_t a) noexcept {
    return ((v + a - 1u) / a) * a;
}

} // namespace

bool LodGpuArena::Initialize(ID3D12Device* device, bool lowVramTier) noexcept {
    Shutdown();
    if (device == nullptr) return false;

    // Exact Resource Budget targets (floored to exact multiple of sizeof(LodQuad)=12 and <= 24-bit quadOffset cap):
    //   LowVram4GB: 64 MB quad arena + 12 MB staging ring (4 MB/frame)
    //   Desktop:   192 MB quad arena + 24 MB staging ring (8 MB/frame)
    constexpr uint64_t kQuadStride    = sizeof(lod::LodQuad);
    constexpr uint64_t kMax24BitBytes = 0x00FFFFF0ull * kQuadStride;
    const uint64_t rawArenaBytes = lowVramTier ? (64ull * 1024ull * 1024ull) : (192ull * 1024ull * 1024ull);
    mArenaBytes        = (std::min(rawArenaBytes, kMax24BitBytes) / kQuadStride) * kQuadStride;
    mStagingSlotBytes  = lowVramTier ? (4ull * 1024ull * 1024ull)   : (8ull * 1024ull * 1024ull);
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
    mActiveQuads = 0u;
    mInitialized = false;
}

void LodGpuArena::ClearAllSections() noexcept {
    mSlices.clear();
    mRetired.clear();
    mFreeBlocks.clear();
    if (mArenaBytes > 0ull) {
        mFreeBlocks.push_back(FreeBlock{ 0u, static_cast<uint32_t>(mArenaBytes) });
    }
    mActiveQuads = 0u;
}

void LodGpuArena::BeginFrame(uint64_t frameIndex) noexcept {
    mCurrentSlot   = static_cast<uint32_t>(frameIndex % kRingSlots);
    mStagingCursor = 0ull;
    while (!mRetired.empty() && frameIndex >= mRetired.front().retireFrame + kRingSlots) {
        FreeBytes(mRetired.front().offset, mRetired.front().size);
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

bool LodGpuArena::EvictOldestSection(uint64_t currentFrame) noexcept {
    if (mSlices.empty()) return false;
    auto oldest = mSlices.begin();
    for (auto it = mSlices.begin(); it != mSlices.end(); ++it) {
        if (it->second.lastUsedFrame < oldest->second.lastUsedFrame) {
            oldest = it;
        }
    }
    if (oldest->second.lastUsedFrame + 2ull >= currentFrame) return false;
    mActiveQuads = (mActiveQuads >= oldest->second.quadCount) ? (mActiveQuads - oldest->second.quadCount) : 0u;
    mRetired.push_back(RetiredBlock{ oldest->second.byteOffset, oldest->second.byteSize, currentFrame });
    mSlices.erase(oldest);
    return true;
}

bool LodGpuArena::UploadSection(
    ID3D12GraphicsCommandList*       cmdList,
    const lod::SectionKey&           key,
    const std::vector<lod::LodQuad>& quads,
    uint64_t                         frameIndex
) noexcept {
    if (!mInitialized || cmdList == nullptr || quads.empty()) return false;
    const uint32_t rawBytes    = static_cast<uint32_t>(quads.size() * sizeof(lod::LodQuad));
    const uint32_t allocSz     = AlignUpMultiple32(rawBytes, static_cast<uint32_t>(sizeof(lod::LodQuad)));
    const uint32_t stagedBytes = AlignUpPow2(rawBytes, 16u);

    // Enforce per-frame upload staging cap (< 0.5 ms budget)
    if (mStagingCursor + stagedBytes > mStagingSlotBytes) return false;

    // Retire old slice if replacing
    if (auto it = mSlices.find(key); it != mSlices.end()) {
        mActiveQuads = (mActiveQuads >= it->second.quadCount) ? (mActiveQuads - it->second.quadCount) : 0u;
        mRetired.push_back(RetiredBlock{ it->second.byteOffset, it->second.byteSize, frameIndex });
        mSlices.erase(it);
    }

    uint32_t dstOff = 0u;
    while (!AllocBytes(allocSz, dstOff)) {
        if (!EvictOldestSection(frameIndex)) return false;
    }
    if ((dstOff % static_cast<uint32_t>(sizeof(lod::LodQuad))) != 0u) {
        core::LogFormat("ERROR", "[LodGpuArena] Misaligned dstOff=%u (not multiple of 12)!", dstOff);
        FreeBytes(dstOff, allocSz);
        return false;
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
    sl.blockStep     = 1u << key.detailLevel;
    sl.originX       = key.secX * (static_cast<int32_t>(lod::kSectionGridDim) << key.detailLevel);
    sl.originZ       = key.secZ * (static_cast<int32_t>(lod::kSectionGridDim) << key.detailLevel);
    sl.lastUsedFrame = frameIndex;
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
    return &it->second;
}

} // namespace bedrocklod::render
