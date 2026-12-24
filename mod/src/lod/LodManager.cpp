#include "lod/LodManager.h"
#include "core/LogDir.h"
#include "core/Logger.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <map>

namespace bedrocklod::lod {
namespace {

inline int32_t FloorDivPow2(int32_t v, int shift) noexcept {
    const int32_t d = 1 << shift;
    return (v >= 0) ? (v >> shift) : -(((-v) + (d - 1)) >> shift);
}

inline int32_t FloorDiv4(int32_t v) noexcept { return FloorDivPow2(v, 2); }
inline int32_t FloorDiv2(int32_t v) noexcept { return FloorDivPow2(v, 1); }

} // namespace

LodManager& LodManager::Instance() noexcept {
    static LodManager* sInst = new LodManager();
    return *sInst;
}

void LodManager::Start(bool lowVramTier) noexcept {
    if (mRunning.exchange(true, std::memory_order_acq_rel)) return;
    mLowVramTier.store(lowVramTier, std::memory_order_release);

    // Capture startup baseline and probe only strictly-locked worlds (never latch unlocked save on menu).
    bedrock::WorldKeyResolver::CaptureMenuBaseline();
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        mActiveWorld = bedrock::WorldKeyResolver::DetectActiveLocalWorld(false);
        mLastWorldCheckMs.store(::GetTickCount64(), std::memory_order_relaxed);
        core::LogFormat("INFO", "[LodManager] Active world=\"%s\" key=%s local=%d locked=%d method=%s",
                        mActiveWorld.worldName.c_str(), mActiveWorld.worldKey.c_str(),
                        mActiveWorld.isLocalSave ? 1 : 0, mActiveWorld.isLocked ? 1 : 0,
                        mActiveWorld.detectMethod.empty() ? "none" : mActiveWorld.detectMethod.c_str());
    }

    const uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
    const uint32_t workerCount = std::clamp(hw / 2u, 1u, 4u);
    mWorkers.reserve(workerCount);
    for (uint32_t i = 0u; i < workerCount; ++i) {
        mWorkers.emplace_back([this]() {
            ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            WorkerLoop();
        });
    }
    mSeederThread = std::thread([this]() {
        ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        SeederLoop();
    });
    mPollerThread = std::thread([this]() {
        ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        WorldPollerLoop();
    });
}

void LodManager::Stop() noexcept {
    if (!mRunning.exchange(false, std::memory_order_acq_rel)) return;
    mWorkerCv.notify_all();
    for (auto& th : mWorkers) {
        if (th.joinable()) th.join();
    }
    mWorkers.clear();
    if (mPollerThread.joinable()) mPollerThread.join();
    if (mSeederThread.joinable()) mSeederThread.join();
    mDatabase.Close();
}

bool LodManager::EnsureDatabaseOpenForDim(int32_t dimId) {
    if (dimId < 0 || mActiveWorld.worldKey.empty()) return false;
    if (mDatabase.IsOpen() && mDbOpenDim == dimId) return true;
    mDatabase.Close();
    mDbOpenDim = -999;
    const bool lowMem = mLowVramTier.load(std::memory_order_relaxed);
    if (mDatabase.Open(core::GetLodCacheDir(), mActiveWorld.worldKey, dimId, lowMem)) {
        mDbOpenDim = dimId;
        mCachedSectionCount.store(static_cast<uint32_t>(mDatabase.TotalSectionCount()), std::memory_order_relaxed);
        return true;
    }
    return false;
}

void LodManager::MarkInWorldActive(bool active) noexcept {
    const bool prev = mInWorldActive.exchange(active, std::memory_order_acq_rel);
    if (active && !prev) {
        mForceWorldPoll.store(true, std::memory_order_release);
    } else if (!active && prev) {
        mMenuBaselineNeeded.store(true, std::memory_order_release);
    }
}

void LodManager::ApplyDetectedWorld(const bedrock::ActiveWorldInfo& detected) noexcept {
    bool switched = false;
    std::string oldName, oldKey;
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        const bool keyChanged  = (detected.worldKey != mActiveWorld.worldKey);
        const bool lockUpgrade = (!keyChanged && !mActiveWorld.worldKey.empty() && detected.isLocked && !mActiveWorld.isLocked);
        if (keyChanged || lockUpgrade) {
            oldName = mActiveWorld.worldName;
            oldKey  = mActiveWorld.worldKey;
            if (keyChanged) {
                mDatabase.Close();
                mDbOpenDim = -999;
                mDesiredSections.clear();
                mLoadedOrQueued.clear();
                mLoadQueue.clear();
                mReadyUploads.clear();
                mLastRingCx     = 0x7FFFFFFF;
                mLastRingCz     = 0x7FFFFFFF;
                mLastRingNative = 0.0f;
                mLastRingTarget = 0.0f;
                mCachedSectionCount.store(0u, std::memory_order_relaxed);
                mSeederQueueDepth.store(0u, std::memory_order_relaxed);
            }
            mActiveWorld = detected;
            switched     = keyChanged;
        }
    }
    if (switched) {
        core::LogFormat("INFO", "[LodManager] World switched: \"%s\" (%s) -> \"%s\" (%s) [locked=%d method=%s]",
                        oldName.c_str(), oldKey.c_str(),
                        detected.worldName.c_str(), detected.worldKey.c_str(),
                        detected.isLocked ? 1 : 0,
                        detected.detectMethod.empty() ? "none" : detected.detectMethod.c_str());
        mWorldEpoch.fetch_add(1u, std::memory_order_acq_rel);
        mPendingArenaClear.store(true, std::memory_order_release);
        mWorkerCv.notify_all();
    }
}

void LodManager::WorldPollerLoop() {
    while (mRunning.load(std::memory_order_acquire)) {
        if (mMenuBaselineNeeded.exchange(false, std::memory_order_acq_rel)) {
            bedrock::WorldKeyResolver::CaptureMenuBaseline();
        }

        const bool inWorld = mInWorldActive.load(std::memory_order_acquire);
        bool hasWorld = false;
        {
            std::lock_guard<std::mutex> lk(mStateMutex);
            hasWorld = !mActiveWorld.worldKey.empty();
        }

        const uint64_t nowMs  = ::GetTickCount64();
        const uint64_t prevMs = mLastWorldCheckMs.load(std::memory_order_relaxed);
        const uint64_t intervalMs = (inWorld && !hasWorld) ? 500ull : 1500ull;
        const bool forced = mForceWorldPoll.exchange(false, std::memory_order_acq_rel);

        if (forced || prevMs == 0ull || (nowMs - prevMs) >= intervalMs) {
            mLastWorldCheckMs.store(nowMs, std::memory_order_relaxed);
            if (inWorld) {
                const auto detected = bedrock::WorldKeyResolver::DetectActiveLocalWorld(true);
                if (!detected.worldKey.empty()) {
                    ApplyDetectedWorld(detected);
                }
            } else {
                // On main menu: only update if an OS lock is actively held; otherwise keep empty (no stale latching).
                const auto detected = bedrock::WorldKeyResolver::DetectActiveLocalWorld(false);
                if (detected.isLocked) {
                    ApplyDetectedWorld(detected);
                }
            }
        }
        ::Sleep(250u);
    }
}

void LodManager::OnWorldOrDimensionChanged(int32_t newDimensionId) noexcept {
    // Zero synchronous disk I/O here (may run on Present/render thread): pause in-world fallback until
    // camera frames resume so menu_exit never latches a closed save, and let WorldPollerLoop re-detect!
    mInWorldActive.store(false, std::memory_order_release);
    mMenuBaselineNeeded.store(true, std::memory_order_release);
    if (newDimensionId >= 0) {
        mActiveDimId.store(newDimensionId, std::memory_order_release);
    }
    mWorldEpoch.fetch_add(1u, std::memory_order_acq_rel);
    mPendingArenaClear.store(true, std::memory_order_release);
    mForceWorldPoll.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        mDatabase.Close();
        mDbOpenDim = -999;
        // Clear active world on reset so the background poller detects the next entered world cleanly (never latching closed world!)
        mActiveWorld = bedrock::ActiveWorldInfo{};
        mDesiredSections.clear();
        mLoadedOrQueued.clear();
        mLoadQueue.clear();
        mReadyUploads.clear();
        mLastRingCx     = 0x7FFFFFFF;
        mLastRingCz     = 0x7FFFFFFF;
        mLastRingNative = 0.0f;
        mLastRingTarget = 0.0f;
        mCachedSectionCount.store(0u, std::memory_order_relaxed);
        mSeederQueueDepth.store(0u, std::memory_order_relaxed);
    }
    mWorkerCv.notify_all();
}

void LodManager::RebuildDesiredRingSetLocked(const float camPos[3], float nativeBlocks, float targetLodBlocks) {
    mDesiredSections.clear();

    // Quadtree concentric rings (DL 0..6):
    //   DL 0: 64m sections covering [nativeBlocks*0.75 .. min(targetLod, 512m)]
    //   DL 1: 128m sections covering [512m .. min(targetLod, 1024m)]
    //   DL 2: 256m sections covering [1024m .. min(targetLod, 2048m)]
    //   DL 3: 512m sections covering [2048m .. min(targetLod, 4096m)]
    //   DL 4: 1024m sections covering [4096m .. min(targetLod, 8192m)]
    const bool lowVram = mLowVramTier.load(std::memory_order_relaxed);
    const float maxR   = std::clamp(targetLodBlocks, 256.0f, lowVram ? 4096.0f : 8192.0f);
    const float minInnerR = std::max(0.0f, nativeBlocks - 64.0f);

    static constexpr float kRingOuter[6] = { 512.0f, 1024.0f, 2048.0f, 4096.0f, 8192.0f, 16384.0f };
    const size_t maxSections = lowVram ? 512u : 1536u;

    for (uint8_t dl = 0u; dl < 6u && mDesiredSections.size() < maxSections; ++dl) {
        const float rOuter = std::min(kRingOuter[dl], maxR);
        const float rInner = (dl == 0u) ? minInnerR : std::min(kRingOuter[dl - 1u], maxR);
        if (rOuter <= rInner) continue;

        const int32_t secBlocks = static_cast<int32_t>(kSectionGridDim) << dl;
        const int32_t cSx = FloorDivPow2(static_cast<int32_t>(std::floor(camPos[0])), 6 + dl);
        const int32_t cSz = FloorDivPow2(static_cast<int32_t>(std::floor(camPos[2])), 6 + dl);
        const int32_t rad = static_cast<int32_t>(std::ceil(rOuter / static_cast<float>(secBlocks))) + 1;

        for (int32_t dz = -rad; dz <= rad; ++dz) {
            for (int32_t dx = -rad; dx <= rad; ++dx) {
                const float cxW = (static_cast<float>(cSx + dx) + 0.5f) * static_cast<float>(secBlocks);
                const float czW = (static_cast<float>(cSz + dz) + 0.5f) * static_cast<float>(secBlocks);
                const float dist = std::hypot(cxW - camPos[0], czW - camPos[2]);
                if (dist + static_cast<float>(secBlocks) * 0.72f < rInner) continue;
                if (dist - static_cast<float>(secBlocks) * 0.72f > rOuter) continue;

                const SectionKey k{ dl, cSx + dx, cSz + dz };
                mDesiredSections.push_back(k);
                if (mLoadedOrQueued.find(k) == mLoadedOrQueued.end()) {
                    mLoadedOrQueued.insert(k);
                    mLoadQueue.push_back(k);
                }
                if (mDesiredSections.size() >= maxSections) break;
            }
            if (mDesiredSections.size() >= maxSections) break;
        }
    }
}

void LodManager::UpdateCameraAndBudget(
    const float camPos[3],
    float       nativeRenderDistBlocks,
    float       targetLodDistBlocks,
    bool        lowVramTier
) noexcept {
    // O(1) render-thread update: ZERO synchronous filesystem I/O (WorldPollerLoop handles all disk probes!)
    mLowVramTier.store(lowVramTier, std::memory_order_relaxed);
    MarkInWorldActive(true);

    const int32_t cx = FloorDivPow2(static_cast<int32_t>(std::floor(camPos[0])), 5); // 32m hysteresis
    const int32_t cz = FloorDivPow2(static_cast<int32_t>(std::floor(camPos[2])), 5);

    bool needWake = false;
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        mCamPos[0]       = camPos[0];
        mCamPos[1]       = camPos[1];
        mCamPos[2]       = camPos[2];
        mNativeBlocks    = nativeRenderDistBlocks;
        mTargetLodBlocks = targetLodDistBlocks;
        if (mActiveWorld.worldKey.empty()) return;

        if (cx != mLastRingCx || cz != mLastRingCz ||
            std::fabs(nativeRenderDistBlocks - mLastRingNative) > 24.0f ||
            std::fabs(targetLodDistBlocks - mLastRingTarget) > 64.0f) {
            mLastRingCx     = cx;
            mLastRingCz     = cz;
            mLastRingNative = nativeRenderDistBlocks;
            mLastRingTarget = targetLodDistBlocks;
            RebuildDesiredRingSetLocked(camPos, nativeRenderDistBlocks, targetLodDistBlocks);
            needWake = !mLoadQueue.empty();
        }
    }
    if (needWake) mWorkerCv.notify_all();
}

void LodManager::NotifyLiveChunkBuilt(int32_t cx, int32_t /*cy*/, int32_t cz) noexcept {
    // Mark DL0 section for refresh once background seeder or DB updates
    const SectionKey k{ 0u, FloorDiv4(cx), FloorDiv4(cz) };
    std::lock_guard<std::mutex> lk(mStateMutex);
    if (mLoadedOrQueued.find(k) == mLoadedOrQueued.end() && mLoadQueue.size() < 2048u) {
        mLoadedOrQueued.insert(k);
        mLoadQueue.push_front(k);
        mWorkerCv.notify_one();
    }
}

void LodManager::NotifyLiveBlockChanged(int32_t bx, int32_t /*by*/, int32_t bz) noexcept {
    NotifyLiveChunkBuilt(bx >> 4, 0, bz >> 4);
}

void LodManager::DrainReadyUploads(std::vector<ReadySectionUpload>& outUploads, uint32_t maxCount) noexcept {
    outUploads.clear();
    std::lock_guard<std::mutex> lk(mStateMutex);
    while (!mReadyUploads.empty() && outUploads.size() < maxCount) {
        outUploads.push_back(std::move(mReadyUploads.front()));
        mReadyUploads.pop_front();
    }
}

void LodManager::CopyDesiredSections(std::vector<SectionKey>& outKeys) const noexcept {
    std::lock_guard<std::mutex> lk(mStateMutex);
    outKeys = mDesiredSections;
}

void LodManager::WorkerLoop() {
    while (mRunning.load(std::memory_order_acquire)) {
        SectionKey key{};
        int32_t dimId = 0;
        {
            std::unique_lock<std::mutex> ulk(mWorkerMutex);
            mWorkerCv.wait_for(ulk, std::chrono::milliseconds(100), [&]() {
                if (!mRunning.load(std::memory_order_acquire)) return true;
                std::lock_guard<std::mutex> slk(mStateMutex);
                return !mLoadQueue.empty();
            });
        }
        if (!mRunning.load(std::memory_order_acquire)) break;

        {
            std::lock_guard<std::mutex> slk(mStateMutex);
            if (mLoadQueue.empty()) continue;
            key = mLoadQueue.front();
            mLoadQueue.pop_front();
            dimId = mActiveDimId.load(std::memory_order_relaxed);
            if (!EnsureDatabaseOpenForDim(dimId)) continue;
        }

        LodSection sec{};
        if (!mDatabase.GetSection(key, sec) || sec.Empty()) {
            continue;
        }

        SectionMeshResult mesh{};
        LodMesher::BuildSectionMesh(sec, mesh);
        if (mesh.opaqueQuads.empty() && mesh.waterQuads.empty()) continue;

        ReadySectionUpload up{};
        up.key = key;
        up.quads.reserve(mesh.opaqueQuads.size() + mesh.waterQuads.size());
        up.quads.insert(up.quads.end(), mesh.opaqueQuads.begin(), mesh.opaqueQuads.end());
        up.quads.insert(up.quads.end(), mesh.waterQuads.begin(), mesh.waterQuads.end());
        std::memcpy(up.maxHeightMap, mesh.maxHeightMap, sizeof(up.maxHeightMap));

        {
            std::lock_guard<std::mutex> slk(mStateMutex);
            const size_t maxReady = mLowVramTier.load(std::memory_order_relaxed) ? 64u : 256u;
            if (mReadyUploads.size() < maxReady) {
                mReadyUploads.push_back(std::move(up));
            }
        }
    }
}

void LodManager::BuildParentDetailLevels(LodDatabase& bgDb, uint32_t curEpoch) {
    // Downsample DL0 -> DL1 -> DL2 -> DL3 -> DL4 so distant rings beyond 512m populate automatically in-game!
    for (uint8_t childDl = 0u; childDl <= 3u; ++childDl) {
        if (!mRunning.load(std::memory_order_acquire) ||
            mWorldEpoch.load(std::memory_order_acquire) != curEpoch) {
            return;
        }
        std::vector<SectionKey> childKeys;
        if (!bgDb.ListSectionsAtLevel(childDl, childKeys) || childKeys.empty()) break;

        const uint8_t parentDl = static_cast<uint8_t>(childDl + 1u);
        std::map<std::pair<int32_t, int32_t>, std::vector<SectionKey>> groups;
        for (const auto& ck : childKeys) {
            groups[{ FloorDiv2(ck.secX), FloorDiv2(ck.secZ) }].push_back(ck);
        }

        std::vector<LodSection> parentBatch;
        parentBatch.reserve(32u);
        for (const auto& [pCoord, cList] : groups) {
            if (!mRunning.load(std::memory_order_acquire) ||
                mWorldEpoch.load(std::memory_order_acquire) != curEpoch) {
                return;
            }
            const SectionKey pk{ parentDl, pCoord.first, pCoord.second };
            if (bgDb.HasSection(pk)) continue;

            LodSection childSecs[4];
            const LodSection* childPtrs[4]{};
            for (const auto& ck : cList) {
                const int32_t qx = ck.secX - pCoord.first * 2;
                const int32_t qz = ck.secZ - pCoord.second * 2;
                if (qx >= 0 && qx < 2 && qz >= 0 && qz < 2) {
                    const size_t qIdx = static_cast<size_t>(qz * 2 + qx);
                    if (bgDb.GetSection(ck, childSecs[qIdx]) && !childSecs[qIdx].Empty()) {
                        childPtrs[qIdx] = &childSecs[qIdx];
                    }
                }
            }
            LodSection pSec{};
            ColumnBuilder::Downsample2x2(parentDl, pCoord.first, pCoord.second, childPtrs, pSec);
            if (!pSec.Empty()) {
                parentBatch.push_back(std::move(pSec));
                if (parentBatch.size() >= 16u) {
                    bgDb.PutSectionsBatch(parentBatch);
                    {
                        std::lock_guard<std::mutex> slk(mStateMutex);
                        for (const auto& s : parentBatch) {
                            mLoadedOrQueued.insert(s.key);
                            mLoadQueue.push_front(s.key);
                        }
                    }
                    parentBatch.clear();
                    mWorkerCv.notify_all();
                    ::Sleep(1u);
                }
            }
        }
        if (!parentBatch.empty()) {
            bgDb.PutSectionsBatch(parentBatch);
            {
                std::lock_guard<std::mutex> slk(mStateMutex);
                for (const auto& s : parentBatch) {
                    mLoadedOrQueued.insert(s.key);
                    mLoadQueue.push_front(s.key);
                }
            }
            parentBatch.clear();
            mWorkerCv.notify_all();
        }
    }
}

void LodManager::SeederLoop() {
    // Live-safe background LevelDB seeder: reads local save read-only (zero LOCK) in outward concentric
    // spirals around the player and fills any missing DL0..4 sections in SQLite WAL!
    uint32_t lastEpoch = 0u;
    while (mRunning.load(std::memory_order_acquire)) {
        const auto cfg = core::SettingsManager::Instance().Snapshot();
        if (!cfg.enableBackgroundSeeder) {
            ::Sleep(500u);
            continue;
        }

        const uint32_t curEpoch = mWorldEpoch.load(std::memory_order_acquire);
        if (curEpoch == lastEpoch) {
            ::Sleep(500u);
            continue;
        }
        lastEpoch = curEpoch;

        bedrock::ActiveWorldInfo world{};
        int32_t dimId = 0;
        float camX = 0.0f, camZ = 0.0f;
        {
            std::lock_guard<std::mutex> slk(mStateMutex);
            world = mActiveWorld;
            dimId = mActiveDimId.load(std::memory_order_relaxed);
            camX  = mCamPos[0];
            camZ  = mCamPos[2];
        }
        if (!world.isLocalSave || world.worldDir.empty() || world.worldKey.empty() || dimId < 0) continue;

        BedrockLevelDbReader reader;
        if (!reader.OpenReadOnly(world.worldDir)) continue;

        // Find DL0 sections present in LevelDB for active dim that are not yet in SQLite
        std::map<std::pair<int32_t, int32_t>, std::vector<ChunkCoordKey>> secChunks;
        for (const auto& ck : reader.DiscoveredChunks()) {
            if (ck.dim != dimId) continue;
            secChunks[{ FloorDiv4(ck.cx), FloorDiv4(ck.cz) }].push_back(ck);
        }

        // Order outward from player position
        std::vector<std::pair<float, std::pair<int32_t, int32_t>>> spiral;
        spiral.reserve(secChunks.size());
        for (const auto& [sc, _] : secChunks) {
            const float wx = (static_cast<float>(sc.first) + 0.5f) * 64.0f;
            const float wz = (static_cast<float>(sc.second) + 0.5f) * 64.0f;
            spiral.push_back({ std::hypot(wx - camX, wz - camZ), sc });
        }
        std::sort(spiral.begin(), spiral.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

        LodDatabase bgDb;
        if (!bgDb.Open(core::GetLodCacheDir(), world.worldKey, dimId, mLowVramTier.load(std::memory_order_relaxed))) {
            continue;
        }

        mSeederQueueDepth.store(static_cast<uint32_t>(spiral.size()), std::memory_order_relaxed);
        std::vector<LodSection> batchWrite;
        uint32_t seededDl0SinceDownsample = 0u;
        for (size_t si = 0u; si < spiral.size() && mRunning.load(std::memory_order_acquire); ++si) {
            if (mWorldEpoch.load(std::memory_order_acquire) != curEpoch) break;
            mSeederQueueDepth.store(static_cast<uint32_t>(spiral.size() - si), std::memory_order_relaxed);

            const auto [sx, sz] = spiral[si].second;
            const SectionKey k0{ 0u, sx, sz };
            if (bgDb.HasSection(k0)) continue;

            const auto& chunkList = secChunks[{ sx, sz }];
            ChunkColumns16x16 cols[16];
            const ChunkColumns16x16* ptrs[16]{};
            for (const auto& ck : chunkList) {
                DecodedChunk dec{};
                if (reader.ReadChunk(ck.dim, ck.cx, ck.cz, dec)) {
                    const int32_t lx = ck.cx - sx * 4;
                    const int32_t lz = ck.cz - sz * 4;
                    if (lx >= 0 && lx < 4 && lz >= 0 && lz < 4) {
                        const uint32_t slot = static_cast<uint32_t>(lz * 4 + lx);
                        ColumnBuilder::BuildChunkColumns(dec, cols[slot]);
                        ptrs[slot] = &cols[slot];
                        mSeededChunksTotal.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            }
            LodSection sec0{};
            ColumnBuilder::AssembleSectionDL0(sx, sz, ptrs, sec0);
            if (!sec0.Empty()) {
                batchWrite.push_back(std::move(sec0));
                ++seededDl0SinceDownsample;
                if (batchWrite.size() >= 16u) {
                    bgDb.PutSectionsBatch(batchWrite);
                    {
                        std::lock_guard<std::mutex> slk(mStateMutex);
                        for (const auto& s : batchWrite) {
                            mLoadedOrQueued.insert(s.key);
                            mLoadQueue.push_front(s.key);
                        }
                    }
                    batchWrite.clear();
                    mWorkerCv.notify_all();
                }
                if (seededDl0SinceDownsample >= 64u) {
                    seededDl0SinceDownsample = 0u;
                    BuildParentDetailLevels(bgDb, curEpoch);
                }
            }
            ::Sleep(2u); // Gentle CPU pacing so Minecraft maintains 100% smooth frametimes
        }
        if (!batchWrite.empty()) {
            bgDb.PutSectionsBatch(batchWrite);
            {
                std::lock_guard<std::mutex> slk(mStateMutex);
                for (const auto& s : batchWrite) {
                    mLoadedOrQueued.insert(s.key);
                    mLoadQueue.push_front(s.key);
                }
            }
            batchWrite.clear();
            mWorkerCv.notify_all();
        }
        if (mRunning.load(std::memory_order_acquire) && mWorldEpoch.load(std::memory_order_acquire) == curEpoch) {
            BuildParentDetailLevels(bgDb, curEpoch);
        }
        mSeederQueueDepth.store(0u, std::memory_order_relaxed);
        mCachedSectionCount.store(static_cast<uint32_t>(bgDb.TotalSectionCount()), std::memory_order_relaxed);
        bgDb.Close();
    }
}

} // namespace bedrocklod::lod
