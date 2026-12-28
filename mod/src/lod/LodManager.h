#pragma once

#include "bedrock/WorldKeyResolver.h"
#include "core/Settings.h"
#include "interop/BedrockHostApiV1.h"
#include "interop/BedrockModInteropV1.h"
#include "lod/BedrockLevelDbReader.h"
#include "lod/ColumnBuilder.h"
#include "lod/LodDatabase.h"
#include "lod/LodMesher.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bedrocklod::lod {

struct ReadySectionUpload {
    SectionKey           key{};
    std::vector<LodQuad> quads;
    uint16_t             maxHeightMap[kSectionColumns]{};
    uint32_t             topColorMap[kSectionColumns]{};
    uint8_t              retryCount = 0u;
};

// Orchestrates quadtree ring selection (variable R_native & R_lod), SQLite WAL section loading,
// live-safe background LevelDB seeding, live RAM chunk patching (Realms + local),
// worker-pool greedy meshing (min(4, cores/2) @ BELOW_NORMAL), and RAM-budgeted LRU section eviction.
class LodManager {
public:
    static LodManager& Instance() noexcept;

    void Start(bool lowVramTier) noexcept;
    void Stop() noexcept;

    void OnWorldOrDimensionChanged(int32_t newDimensionId) noexcept;
    void OnTierChanged(bool lowVramTier) noexcept;
    void MarkInWorldActive(bool active) noexcept;
    void UpdateCameraAndBudget(
        const float camPos[3],
        const float camFwdXZ[2],
        float       nativeRenderDistBlocks,
        float       targetLodDistBlocks,
        bool        lowVramTier
    ) noexcept;

    void SetActiveDimChunkSource(void* dimChunkSource) noexcept;
    void NotifyLiveChunkBuilt(int32_t cx, int32_t cy, int32_t cz, void* chunkSource = nullptr) noexcept;
    void NotifyLiveBlockChanged(int32_t bx, int32_t by, int32_t bz, void* chunkSource = nullptr) noexcept;
    void OnLiveChunkSnapshot(const BedrockLodLiveChunkV1& snapshot) noexcept;

    // Populates a 128x128 camera-centered R32_UINT per-chunk/per-subchunk native mask
    // (bits 0..23 = built subchunks cy=-4..19, bit 31 = FULL_COLUMN settled) and prunes chunks unloaded by Realms.
    void BuildNativeChunkMask(
        const float camPos[3],
        float       nativeRenderDistBlocks,
        bool        probeUnloadNow,
        int32_t&    outOriginChunkX,
        int32_t&    outOriginChunkZ,
        uint32_t    outMask128x128[128u * 128u]
    ) noexcept;

    // Drains ready greedy-meshed sections to upload on the GPU render thread (bounded per frame, strict priority).
    void DrainReadyUploads(std::vector<ReadySectionUpload>& outUploads, uint32_t maxCount) noexcept;

    // Pushes an upload back to the ready queue if GPU staging or arena retirement deferred it.
    void RequeueReadyUpload(ReadySectionUpload&& up) noexcept;

    // Returns current visible section keys desired for this frame's quadtree rings.
    void CopyDesiredSections(std::vector<SectionKey>& outKeys) const noexcept;

    // Requests reload of a desired section missing from the GPU arena (e.g. after LRU eviction).
    void RequestSectionLoad(const SectionKey& key) noexcept;

    // Tracks sections currently resident in LodGpuArena so RebuildDesiredRingSetLocked skips redundant DB reloads.
    void NotifySectionUploaded(const SectionKey& key) noexcept;
    void NotifySectionEvicted(const SectionKey& key) noexcept;
    void ClearResidentGpuKeys() noexcept;

    // Clears the separate ahead-of-time generated cache (preserves real LevelDB/live sections).
    void ClearGeneratedCache() noexcept;

    [[nodiscard]] bool ConsumePendingArenaClear() noexcept {
        return mPendingArenaClear.exchange(false, std::memory_order_acq_rel);
    }

    [[nodiscard]] uint32_t SeederQueueDepth() const noexcept { return mSeederQueueDepth.load(std::memory_order_relaxed); }
    [[nodiscard]] uint32_t SeededChunksTotal() const noexcept { return mSeededChunksTotal.load(std::memory_order_relaxed); }
    [[nodiscard]] uint32_t CachedSectionCount() const noexcept { return mCachedSectionCount.load(std::memory_order_relaxed); }
    [[nodiscard]] uint32_t CachedGenSectionCount() const noexcept { return mCachedGenSectionCount.load(std::memory_order_relaxed); }
    [[nodiscard]] uint32_t DbQueueDepth() const noexcept { return mDbQueueDepth.load(std::memory_order_relaxed); }
    [[nodiscard]] uint32_t HostGenQueueDepth() const noexcept { return mHostGenQueueDepth.load(std::memory_order_relaxed); }
    [[nodiscard]] int32_t  ActiveDimensionId() const noexcept { return mActiveDimId.load(std::memory_order_relaxed); }
    [[nodiscard]] bool     IsHostApiConnected() const noexcept { return mHostApiConnected.load(std::memory_order_relaxed); }
    [[nodiscard]] uint32_t LastMaskedChunkCount() const noexcept { return mLastMaskedChunks.load(std::memory_order_relaxed); }
    [[nodiscard]] int32_t  LastHostLoadedChunkCount() const noexcept { return mLastHostLoadedChunks.load(std::memory_order_relaxed); }
    [[nodiscard]] BedrockHostWorldMetaV1 HostWorldMeta() const noexcept;

private:
    LodManager() = default;
    ~LodManager() { Stop(); }

    void WorkerLoop();
    void HostGenLoop(uint32_t workerIndex);
    void LivePatchLoop();
    void FlushPendingGenWritesLocked(bool force) noexcept;
    void SeederLoop();
    void WorldPollerLoop();
    void RunHostGenParityCheckIfNeeded(const LodSection& realDl0Sec, int32_t dimId) noexcept;
    void ApplyDetectedWorld(const bedrock::ActiveWorldInfo& detected) noexcept;
    void BuildParentDetailLevels(LodDatabase& bgDb, uint32_t curEpoch, bool rebuildChangedParents);
    void RebuildAncestorParents(LodDatabase& bgDb, uint32_t curEpoch, const std::vector<SectionKey>& changedDl0);
    void EnqueueRealUpgradeLocked(const SectionKey& key, bool isCompleteReal) noexcept;
    void PushReadyUploadLocked(ReadySectionUpload&& up, size_t maxReady) noexcept;
    void RebuildDesiredRingSetLocked(const float camPos[3], float nativeBlocks, float targetLodBlocks);
    bool EnsureDatabaseOpenForDim(int32_t dimId);

    std::atomic<bool>     mRunning{ false };
    std::atomic<bool>     mLowVramTier{ false };
    std::atomic<int32_t>  mActiveDimId{ 0 };
    std::atomic<uint32_t> mWorldEpoch{ 1u };
    std::atomic<bool>     mPendingArenaClear{ false };
    std::atomic<bool>     mInWorldActive{ false };
    std::atomic<bool>     mForceWorldPoll{ false };
    std::atomic<bool>     mMenuBaselineNeeded{ false };
    std::atomic<bool>     mIncrementalSeedNeeded{ false };
    std::atomic<uint64_t> mLastWorldCheckMs{ 0ull };
    std::atomic<uint64_t> mLastPolledHostEpoch{ 0ull };
    std::atomic<uint64_t> mLastIncrementalSeedMs{ 0ull };
    std::atomic<uint64_t> mMenuExitCooldownUntilMs{ 0ull };

    mutable std::mutex    mStateMutex;
    float                 mCamPos[3]{ 0.0f, 80.0f, 0.0f };
    float                 mCamFwdXZ[2]{ 0.0f, -1.0f };
    float                 mNativeBlocks = 256.0f;
    float                 mTargetLodBlocks = 4096.0f;
    int32_t               mLastRingCx = 0x7FFFFFFF;
    int32_t               mLastRingCz = 0x7FFFFFFF;
    float                 mLastRingNative = 0.0f;
    float                 mLastRingTarget = 0.0f;

    bedrock::ActiveWorldInfo                         mActiveWorld{};
    LodDatabase                                      mDatabase;
    int32_t                                          mDbOpenDim = -999;

    std::vector<SectionKey>                          mDesiredSections;
    std::unordered_set<SectionKey, SectionKeyHash>   mResidentGpuKeys;
    std::unordered_set<SectionKey, SectionKeyHash>   mInFlightKeys;
    std::unordered_set<SectionKey, SectionKeyHash>   mHostGenQueuedKeys;
    std::unordered_set<SectionKey, SectionKeyHash>   mMissingDbKeys;
    std::unordered_set<SectionKey, SectionKeyHash>   mKnownRealSections;
    std::unordered_set<SectionKey, SectionKeyHash>   mDirtyLiveDl0Sections;
    std::vector<SectionKey>                          mLoadQueue;
    std::vector<SectionKey>                          mHostGenQueue;
    std::vector<ReadySectionUpload>                  mReadyUploads;

    std::mutex                                       mWorkerMutex;
    std::condition_variable                          mWorkerCv;
    std::mutex                                       mHostGenMutex;
    std::condition_variable                          mHostGenCv;
    struct CompactLiveChunk {
        int32_t                           chunkX = 0;
        int32_t                           chunkZ = 0;
        int32_t                           dimId  = 0;
        uint32_t                          subchunkMask = 0u;
        bool                              isBlockEdit  = false;
        uint16_t                          colOffsets[257]{};
        std::vector<BedrockLodLiveSpanV1> spans;
    };

    std::mutex                                       mLivePatchMutex;
    std::condition_variable                          mLivePatchCv;
    std::deque<CompactLiveChunk>                     mLiveSnapshotQueue;
    std::mutex                                       mGenWriteMutex;
    std::vector<LodSection>                          mPendingGenDbWrites;
    uint64_t                                         mLastGenFlushMs = 0ull;
    std::vector<std::thread>                         mWorkers;
    std::vector<std::thread>                         mHostGenThreads;
    std::thread                                      mLivePatchThread;
    std::thread                                      mSeederThread;
    std::thread                                      mPollerThread;

    struct Chunk2DKey {
        int32_t cx = 0;
        int32_t cz = 0;
        bool operator==(const Chunk2DKey& o) const noexcept { return cx == o.cx && cz == o.cz; }
    };
    struct Chunk2DKeyHash {
        size_t operator()(const Chunk2DKey& k) const noexcept {
            return static_cast<size_t>((static_cast<uint64_t>(static_cast<uint32_t>(k.cx)) * 73856093ull) ^
                                       (static_cast<uint64_t>(static_cast<uint32_t>(k.cz)) * 83492791ull));
        }
    };
    struct LiveChunkMaskEntry {
        uint32_t subchunkBits    = 0u;   // bits 0..23 = cy=-4..19, bit 31 = FULL_COLUMN settled
        uint64_t firstSeenMs     = 0ull;
        uint64_t lastSeenMs      = 0ull;
        bool     builtByRenderer = false;
    };

    mutable std::mutex                                           mLiveMaskMutex;
    std::unordered_map<Chunk2DKey, LiveChunkMaskEntry, Chunk2DKeyHash> mLiveNativeChunks;
    std::atomic<void*>                                           mLiveChunkSource{ nullptr };
    std::atomic<uint32_t>                                        mLastMaskedChunks{ 0u };
    std::atomic<int32_t>                                         mLastHostLoadedChunks{ -1 };

    std::atomic<uint32_t> mSeederQueueDepth{ 0u };
    std::atomic<uint32_t> mSeededChunksTotal{ 0u };
    std::atomic<uint32_t> mCachedSectionCount{ 0u };
    std::atomic<uint32_t> mCachedGenSectionCount{ 0u };
    std::atomic<uint32_t> mDbQueueDepth{ 0u };
    std::atomic<uint32_t> mHostGenQueueDepth{ 0u };
    std::atomic<uint32_t> mParityLoggedEpoch{ 0u };
    std::atomic<uint32_t> mAllowedGenWorkers{ 4u };
    std::atomic<bool>     mHostApiConnected{ false };
    std::atomic<bool>     mIsRemoteServer{ false };
    std::atomic<uint32_t> mHostSamplerMask{ 0u };
    BedrockHostWorldMetaV1 mHostMeta{};
};

} // namespace bedrocklod::lod
