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

const BedrockHostApiV1* QueryHostApi() noexcept {
    static std::atomic<const BedrockHostApiV1*> sCached{ nullptr };
    static std::atomic<bool>                    sResolved{ false };
    if (const auto* p = sCached.load(std::memory_order_acquire)) return p;
    if (HMODULE hHost = ::GetModuleHandleW(L"BedrockInjector.dll")) {
        if (auto fn = reinterpret_cast<PFN_BedrockInjector_QueryHostApiV1>(::GetProcAddress(hHost, "BedrockInjector_QueryHostApiV1"))) {
            if (const BedrockHostApiV1* api = fn(BEDROCK_HOST_API_ABI_V1)) {
                sCached.store(api, std::memory_order_release);
                if (!sResolved.exchange(true, std::memory_order_acq_rel)) {
                    core::LogInfo("[LodManager] Connected to priority-5 BedrockInjector.dll (BedrockHostApiV1)");
                }
                return api;
            }
        }
    }
    return nullptr;
}

// Pure bilinear-height + nearest-biome upsampler from coarse grid (16x16 or 32x32) to 64x64 section columns.
void ExpandCoarseSamplesTo64x64(
    const BedrockHostTerrainSampleV1* coarse,
    uint32_t                          coarseDim,
    BedrockHostTerrainSampleV1        out64[kSectionColumns]
) noexcept {
    if (coarseDim == kSectionGridDim) {
        std::memcpy(out64, coarse, sizeof(BedrockHostTerrainSampleV1) * kSectionColumns);
        return;
    }
    const float scale = static_cast<float>(coarseDim) / static_cast<float>(kSectionGridDim);
    for (uint32_t z = 0u; z < kSectionGridDim; ++z) {
        const float fz  = (static_cast<float>(z) + 0.5f) * scale - 0.5f;
        const float cz  = std::clamp(fz, 0.0f, static_cast<float>(coarseDim - 1u));
        const uint32_t z0 = static_cast<uint32_t>(std::floor(cz));
        const uint32_t z1 = std::min(z0 + 1u, coarseDim - 1u);
        const float tz  = cz - static_cast<float>(z0);
        const uint32_t zn = std::min<uint32_t>(static_cast<uint32_t>(std::lround(cz)), coarseDim - 1u);

        for (uint32_t x = 0u; x < kSectionGridDim; ++x) {
            const float fx  = (static_cast<float>(x) + 0.5f) * scale - 0.5f;
            const float cx  = std::clamp(fx, 0.0f, static_cast<float>(coarseDim - 1u));
            const uint32_t x0 = static_cast<uint32_t>(std::floor(cx));
            const uint32_t x1 = std::min(x0 + 1u, coarseDim - 1u);
            const float tx  = cx - static_cast<float>(x0);
            const uint32_t xn = std::min<uint32_t>(static_cast<uint32_t>(std::lround(cx)), coarseDim - 1u);

            const auto& nearest = coarse[zn * coarseDim + xn];
            BedrockHostTerrainSampleV1 dst = nearest;
            if ((nearest.flags & BEDROCK_SAMPLE_FLAG_VALID) != 0u) {
                const auto& s00 = coarse[z0 * coarseDim + x0];
                const auto& s10 = coarse[z0 * coarseDim + x1];
                const auto& s01 = coarse[z1 * coarseDim + x0];
                const auto& s11 = coarse[z1 * coarseDim + x1];
                const float y00 = ((s00.flags & BEDROCK_SAMPLE_FLAG_VALID) != 0u) ? static_cast<float>(s00.surfaceY) : static_cast<float>(nearest.surfaceY);
                const float y10 = ((s10.flags & BEDROCK_SAMPLE_FLAG_VALID) != 0u) ? static_cast<float>(s10.surfaceY) : static_cast<float>(nearest.surfaceY);
                const float y01 = ((s01.flags & BEDROCK_SAMPLE_FLAG_VALID) != 0u) ? static_cast<float>(s01.surfaceY) : static_cast<float>(nearest.surfaceY);
                const float y11 = ((s11.flags & BEDROCK_SAMPLE_FLAG_VALID) != 0u) ? static_cast<float>(s11.surfaceY) : static_cast<float>(nearest.surfaceY);
                const float y0  = y00 + (y10 - y00) * tx;
                const float y1  = y01 + (y11 - y01) * tx;
                const int16_t interpY = static_cast<int16_t>(std::clamp<int32_t>(static_cast<int32_t>(std::lround(y0 + (y1 - y0) * tz)), kWorldMinY, 384));
                dst.surfaceY = interpY;
                if (interpY < dst.seaLevel) dst.flags |= BEDROCK_SAMPLE_FLAG_UNDERWATER;
                else                        dst.flags &= ~BEDROCK_SAMPLE_FLAG_UNDERWATER;
            }
            out64[z * kSectionGridDim + x] = dst;
        }
    }
}

void BuildSectionFromHostSamples(
    const SectionKey&                 key,
    const BedrockHostTerrainSampleV1* samples,
    LodSection&                       outSec
) noexcept {
    outSec = {};
    outSec.key = key;
    outSec.spans.reserve(kSectionColumns * 2u);

    // IMPORTANT: Push spans TOP-DOWN (matching ColumnBuilder.cpp) so spans[0] is always the topmost
    // surface and LodMesher's 2D greedy rectangle merger compresses dry-land & water surfaces cleanly.
    for (uint32_t z = 0u; z < kSectionGridDim; ++z) {
        for (uint32_t x = 0u; x < kSectionGridDim; ++x) {
            const uint32_t col = z * kSectionGridDim + x;
            outSec.colOffsets[col] = static_cast<uint32_t>(outSec.spans.size());
            const BedrockHostTerrainSampleV1& s = samples[col];
            if ((s.flags & BEDROCK_SAMPLE_FLAG_VALID) == 0u) {
                outSec.maxHeightMap[col] = 0u;
                continue;
            }

            const int32_t surfY = std::clamp<int32_t>(s.surfaceY, kWorldMinY, 384);
            const int32_t seaY  = std::clamp<int32_t>(s.seaLevel, kWorldMinY, 384);
            const uint8_t r = static_cast<uint8_t>((s.rgb24 >> 16u) & 0xFFu);
            const uint8_t g = static_cast<uint8_t>((s.rgb24 >> 8u)  & 0xFFu);
            const uint8_t b = static_cast<uint8_t>( s.rgb24         & 0xFFu);

            if ((s.flags & BEDROCK_SAMPLE_FLAG_UNDERWATER) != 0u && surfY < seaY) {
                // Topmost translucent water column FIRST, seafloor solid span SECOND
                const int32_t depth = std::clamp(seaY - surfY, 1, 255);
                const uint8_t wMeta = static_cast<uint8_t>(std::min(255, depth * 8));
                outSec.spans.push_back(ColumnSpan::Make(
                    seaY, static_cast<uint32_t>(depth), 15u, 0u, static_cast<uint8_t>(kSpanFlagWater),
                    r, g, b, wMeta
                ));
                const uint32_t bedH = static_cast<uint32_t>(std::clamp(surfY - kWorldMinY + 1, 1, 10));
                outSec.spans.push_back(ColumnSpan::Make(
                    surfY, bedH, 4u, 0u, static_cast<uint8_t>(kSpanFlagSolid),
                    92u, 90u, 78u, 0u
                ));
                outSec.maxHeightMap[col] = static_cast<uint16_t>(std::clamp(seaY - kWorldMinY, 0, 1023));
            } else {
                // Topmost dry surface cap FIRST, subsurface solid cliff skirt SECOND
                const int32_t skirtBot = ((s.flags & BEDROCK_SAMPLE_FLAG_FLAT) != 0u)
                    ? kWorldMinY
                    : std::max(kWorldMinY, std::min(surfY - 14, seaY - 12));
                const int32_t totalH = std::max(1, surfY - skirtBot + 1);
                outSec.spans.push_back(ColumnSpan::Make(
                    surfY, static_cast<uint32_t>(std::min(totalH, 2)), 15u, 0u, static_cast<uint8_t>(kSpanFlagSolid),
                    r, g, b, (s.surfaceClass == BEDROCK_SURFACE_GRASS) ? 2u : 0u
                ));
                if (totalH > 2) {
                    const uint8_t sr = static_cast<uint8_t>((static_cast<uint32_t>(r) * 55u + 115u * 45u) / 100u);
                    const uint8_t sg = static_cast<uint8_t>((static_cast<uint32_t>(g) * 55u + 112u * 45u) / 100u);
                    const uint8_t sb = static_cast<uint8_t>((static_cast<uint32_t>(b) * 55u + 108u * 45u) / 100u);
                    outSec.spans.push_back(ColumnSpan::Make(
                        surfY - 2, static_cast<uint32_t>(totalH - 2), 11u, 0u, static_cast<uint8_t>(kSpanFlagSolid),
                        sr, sg, sb, 1u
                    ));
                }
                outSec.maxHeightMap[col] = static_cast<uint16_t>(std::clamp(surfY - kWorldMinY, 0, 1023));
            }
        }
    }
    outSec.colOffsets[kSectionColumns] = static_cast<uint32_t>(outSec.spans.size());
}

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
    mHostGenThread = std::thread([this]() {
        ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        HostGenLoop();
    });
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
    mHostGenCv.notify_all();
    for (auto& th : mWorkers) {
        if (th.joinable()) th.join();
    }
    mWorkers.clear();
    if (mHostGenThread.joinable()) mHostGenThread.join();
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
        mCachedGenSectionCount.store(static_cast<uint32_t>(mDatabase.TotalGenSectionCount()), std::memory_order_relaxed);
        return true;
    }
    return false;
}

BedrockHostWorldMetaV1 LodManager::HostWorldMeta() const noexcept {
    std::lock_guard<std::mutex> lk(mStateMutex);
    return mHostMeta;
}

void LodManager::ClearGeneratedCache() noexcept {
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        mDatabase.ClearGenSections();
        mCachedGenSectionCount.store(0u, std::memory_order_relaxed);
        mMissingDbKeys.clear();
        mInFlightKeys.clear();
        mHostGenQueuedKeys.clear();
        mLoadQueue.clear();
        mHostGenQueue.clear();
        mReadyUploads.clear();
        mDbQueueDepth.store(0u, std::memory_order_relaxed);
        mHostGenQueueDepth.store(0u, std::memory_order_relaxed);
        mLastRingCx = 0x7FFFFFFF;
        mLastRingCz = 0x7FFFFFFF;
    }
    mPendingArenaClear.store(true, std::memory_order_release);
    mWorkerCv.notify_all();
    mHostGenCv.notify_all();
    core::LogInfo("[LodManager] Cleared ahead-of-time generated worldgen cache.");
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
                mInFlightKeys.clear();
                mHostGenQueuedKeys.clear();
                mMissingDbKeys.clear();
                mKnownRealSections.clear();
                mDirtyLiveDl0Sections.clear();
                mLoadQueue.clear();
                mHostGenQueue.clear();
                mReadyUploads.clear();
                mDbQueueDepth.store(0u, std::memory_order_relaxed);
                mHostGenQueueDepth.store(0u, std::memory_order_relaxed);
                mLastRingCx     = 0x7FFFFFFF;
                mLastRingCz     = 0x7FFFFFFF;
                mLastRingNative = 0.0f;
                mLastRingTarget = 0.0f;
                mCachedSectionCount.store(0u, std::memory_order_relaxed);
                mSeederQueueDepth.store(0u, std::memory_order_relaxed);
                mIncrementalSeedNeeded.store(false, std::memory_order_relaxed);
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

            // Poll priority-5 BedrockInjector.dll host runtime metadata (seed, generatorType, levelName, samplerMask)
            BedrockHostWorldMetaV1 hostMeta{};
            hostMeta.structSize = sizeof(hostMeta);
            bool haveHostMeta = false;
            if (const BedrockHostApiV1* hostApi = QueryHostApi()) {
                mHostApiConnected.store(true, std::memory_order_relaxed);
                if (hostApi->GetWorldMetadata != nullptr && hostApi->GetWorldMetadata(&hostMeta) != 0) {
                    haveHostMeta = true;
                    const uint32_t prevMask = mHostSamplerMask.exchange(hostMeta.hasGeneratorSampler, std::memory_order_acq_rel);
                    {
                        std::lock_guard<std::mutex> lk(mStateMutex);
                        mHostMeta = hostMeta;
                        if (prevMask == 0u && hostMeta.hasGeneratorSampler != 0u) {
                            // Host worldgen sampler just became live: allow previously missing DB keys to generate!
                            mMissingDbKeys.clear();
                            mLastRingCx = 0x7FFFFFFF;
                            mLastRingCz = 0x7FFFFFFF;
                        }
                    }
                    if (prevMask == 0u && hostMeta.hasGeneratorSampler != 0u) {
                        core::LogFormat("INFO", "[LodManager] BedrockHostApiV1 worldgen ACTIVE: world=\"%s\" seed=%lld gen=%d samplerMask=0x%X",
                                        hostMeta.levelName, static_cast<long long>(hostMeta.randomSeed),
                                        hostMeta.generatorType, hostMeta.hasGeneratorSampler);
                        mWorkerCv.notify_all();
                    }
                }
            }

            if (inWorld) {
                auto detected = bedrock::WorldKeyResolver::DetectActiveLocalWorld(true);
                if (detected.worldKey.empty() && haveHostMeta && hostMeta.levelName[0] != '\0') {
                    // Realm / remote server / unindexed world identity from BedrockHostApiV1
                    char keyBuf[160]{};
                    std::snprintf(keyBuf, sizeof(keyBuf), "host_%s_%llX",
                                  hostMeta.levelName, static_cast<unsigned long long>(hostMeta.randomSeed));
                    detected.worldKey     = keyBuf;
                    detected.worldName    = hostMeta.levelName;
                    detected.detectMethod = "host_api";
                    detected.isLocalSave  = false;
                    detected.isLocked     = true;
                }
                if (!detected.worldKey.empty()) {
                    ApplyDetectedWorld(detected);
                }
            } else {
                // On main menu (or within 2.5s cooldown after menu_exit): NEVER latch a closing save's WAL!
                if (nowMs >= mMenuExitCooldownUntilMs.load(std::memory_order_acquire) &&
                    haveHostMeta && hostMeta.isLocalServer != 0u) {
                    const auto detected = bedrock::WorldKeyResolver::DetectActiveLocalWorld(false);
                    if (detected.isLocked) {
                        ApplyDetectedWorld(detected);
                    }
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
    if (newDimensionId < 0) {
        mMenuExitCooldownUntilMs.store(::GetTickCount64() + 2500ull, std::memory_order_release);
    } else {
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
        mInFlightKeys.clear();
        mHostGenQueuedKeys.clear();
        mMissingDbKeys.clear();
        mKnownRealSections.clear();
        mDirtyLiveDl0Sections.clear();
        mLoadQueue.clear();
        mHostGenQueue.clear();
        mReadyUploads.clear();
        mDbQueueDepth.store(0u, std::memory_order_relaxed);
        mHostGenQueueDepth.store(0u, std::memory_order_relaxed);
        mLastRingCx     = 0x7FFFFFFF;
        mLastRingCz     = 0x7FFFFFFF;
        mLastRingNative = 0.0f;
        mLastRingTarget = 0.0f;
        mCachedSectionCount.store(0u, std::memory_order_relaxed);
        mSeederQueueDepth.store(0u, std::memory_order_relaxed);
        mIncrementalSeedNeeded.store(false, std::memory_order_relaxed);
    }
    mWorkerCv.notify_all();
}

void LodManager::RebuildDesiredRingSetLocked(const float camPos[3], float nativeBlocks, float targetLodBlocks) {
    mDesiredSections.clear();

    // Quadtree concentric rings (DL 0..5), nearest-first priority per ring with wider inner overlap
    // so forward-flight native chunk edges never show an empty moat.
    const bool lowVram = mLowVramTier.load(std::memory_order_relaxed);
    const float maxR   = std::clamp(targetLodBlocks, 256.0f, lowVram ? 4096.0f : 8192.0f);
    const float minInnerR = std::max(0.0f, nativeBlocks - 128.0f);

    static constexpr float kRingOuter[6] = { 512.0f, 1024.0f, 2048.0f, 4096.0f, 8192.0f, 16384.0f };
    const size_t maxSections = lowVram ? 640u : 2048u;

    struct RingCand {
        float      dist;
        SectionKey key;
    };
    std::vector<RingCand> ringCands;

    for (uint8_t dl = 0u; dl < 6u && mDesiredSections.size() < maxSections; ++dl) {
        const float rOuter = std::min(kRingOuter[dl], maxR);
        const float rInner = (dl == 0u) ? minInnerR : std::min(kRingOuter[dl - 1u], maxR);
        if (rOuter <= rInner) continue;

        const int32_t secBlocks = static_cast<int32_t>(kSectionGridDim) << dl;
        const int32_t cSx = FloorDivPow2(static_cast<int32_t>(std::floor(camPos[0])), 6 + dl);
        const int32_t cSz = FloorDivPow2(static_cast<int32_t>(std::floor(camPos[2])), 6 + dl);
        const int32_t rad = static_cast<int32_t>(std::ceil(rOuter / static_cast<float>(secBlocks))) + 1;

        ringCands.clear();
        for (int32_t dz = -rad; dz <= rad; ++dz) {
            for (int32_t dx = -rad; dx <= rad; ++dx) {
                const float cxW = (static_cast<float>(cSx + dx) + 0.5f) * static_cast<float>(secBlocks);
                const float czW = (static_cast<float>(cSz + dz) + 0.5f) * static_cast<float>(secBlocks);
                const float dist = std::hypot(cxW - camPos[0], czW - camPos[2]);
                if (dist + static_cast<float>(secBlocks) * 0.72f < rInner) continue;
                if (dist - static_cast<float>(secBlocks) * 0.72f > rOuter) continue;
                ringCands.push_back(RingCand{ dist, SectionKey{ dl, cSx + dx, cSz + dz } });
            }
        }

        std::sort(ringCands.begin(), ringCands.end(), [](const RingCand& a, const RingCand& b) {
            return a.dist < b.dist;
        });

        for (const auto& rc : ringCands) {
            mDesiredSections.push_back(rc.key);
            if (mInFlightKeys.find(rc.key) == mInFlightKeys.end() &&
                mHostGenQueuedKeys.find(rc.key) == mHostGenQueuedKeys.end() &&
                mMissingDbKeys.find(rc.key) == mMissingDbKeys.end() &&
                mLoadQueue.size() < 4096u) {
                mInFlightKeys.insert(rc.key);
                mLoadQueue.push_back(rc.key);
            }
            if (mDesiredSections.size() >= maxSections) break;
        }
    }
    mDbQueueDepth.store(static_cast<uint32_t>(mLoadQueue.size()), std::memory_order_relaxed);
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
    // Track newly built DL0 section coords; trigger targeted incremental LevelDB update ONLY for dirty DL0 keys.
    const SectionKey k{ 0u, FloorDiv4(cx), FloorDiv4(cz) };
    bool needWake = false;
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        if (mKnownRealSections.find(k) == mKnownRealSections.end()) {
            if (mDirtyLiveDl0Sections.size() < 256u) {
                mDirtyLiveDl0Sections.insert(k);
            }
            mIncrementalSeedNeeded.store(true, std::memory_order_release);
        }
        if (mInFlightKeys.find(k) == mInFlightKeys.end() &&
            mMissingDbKeys.find(k) == mMissingDbKeys.end() &&
            mLoadQueue.size() < 2048u) {
            mInFlightKeys.insert(k);
            mLoadQueue.push_front(k);
            needWake = true;
        }
    }
    if (needWake) mWorkerCv.notify_one();
}

void LodManager::NotifyLiveBlockChanged(int32_t bx, int32_t /*by*/, int32_t bz) noexcept {
    const SectionKey k{ 0u, FloorDiv4(bx >> 4), FloorDiv4(bz >> 4) };
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        mKnownRealSections.erase(k);
        mMissingDbKeys.erase(k);
        if (mDirtyLiveDl0Sections.size() < 256u) {
            mDirtyLiveDl0Sections.insert(k);
        }
    }
    mIncrementalSeedNeeded.store(true, std::memory_order_release);
    NotifyLiveChunkBuilt(bx >> 4, 0, bz >> 4);
}

void LodManager::RequestSectionLoad(const SectionKey& key) noexcept {
    bool needWake = false;
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        if (mActiveWorld.worldKey.empty()) return;
        if (mInFlightKeys.find(key) != mInFlightKeys.end()) return;
        if (mHostGenQueuedKeys.find(key) != mHostGenQueuedKeys.end()) return;
        if (mMissingDbKeys.find(key) != mMissingDbKeys.end()) return;
        if (mLoadQueue.size() >= 4096u) return;
        mInFlightKeys.insert(key);
        mLoadQueue.push_back(key);
        mDbQueueDepth.store(static_cast<uint32_t>(mLoadQueue.size()), std::memory_order_relaxed);
        needWake = true;
    }
    if (needWake) mWorkerCv.notify_one();
}

void LodManager::DrainReadyUploads(std::vector<ReadySectionUpload>& outUploads, uint32_t maxCount) noexcept {
    outUploads.clear();
    std::lock_guard<std::mutex> lk(mStateMutex);
    while (!mReadyUploads.empty() && outUploads.size() < maxCount) {
        mInFlightKeys.erase(mReadyUploads.front().key);
        outUploads.push_back(std::move(mReadyUploads.front()));
        mReadyUploads.pop_front();
    }
}

void LodManager::CopyDesiredSections(std::vector<SectionKey>& outKeys) const noexcept {
    std::lock_guard<std::mutex> lk(mStateMutex);
    outKeys = mDesiredSections;
}

void LodManager::RunHostGenParityCheckIfNeeded(const LodSection& realDl0Sec, int32_t dimId) noexcept {
    if (dimId != 0 || realDl0Sec.key.detailLevel != 0u) return;
    const uint32_t curEpoch = mWorldEpoch.load(std::memory_order_acquire);
    if (mParityLoggedEpoch.load(std::memory_order_acquire) == curEpoch) return;
    if ((mHostSamplerMask.load(std::memory_order_acquire) & (BEDROCK_HOST_SAMPLER_OVERWORLD | BEDROCK_HOST_SAMPLER_FLAT)) == 0u) return;

    // Collect up to 9 spaced valid columns from this real LevelDB DL0 section
    struct RealCol { uint32_t lx, lz; int32_t realY; bool realWater; };
    std::vector<RealCol> cols;
    cols.reserve(9u);
    uint32_t validCols = 0u;
    for (uint32_t z = 0u; z < kSectionGridDim; ++z) {
        for (uint32_t x = 0u; x < kSectionGridDim; ++x) {
            const uint32_t c = z * kSectionGridDim + x;
            const uint32_t b = realDl0Sec.colOffsets[c];
            const uint32_t e = realDl0Sec.colOffsets[c + 1u];
            if (b < e) {
                ++validCols;
                if (((x & 15u) == 8u) && ((z & 15u) == 8u) && cols.size() < 9u) {
                    const ColumnSpan top = realDl0Sec.spans[b];
                    cols.push_back(RealCol{ x, z, top.YTopWorld(), (top.Flags() & kSpanFlagWater) != 0u });
                }
            }
        }
    }
    if (validCols < 256u || cols.size() < 4u) return;

    const BedrockHostApiV1* hostApi = QueryHostApi();
    if (hostApi == nullptr || hostApi->SampleTerrainGrid == nullptr) return;
    if (mParityLoggedEpoch.exchange(curEpoch, std::memory_order_acq_rel) == curEpoch) return;

    const int32_t originX = realDl0Sec.key.secX * static_cast<int32_t>(kSectionGridDim);
    const int32_t originZ = realDl0Sec.key.secZ * static_cast<int32_t>(kSectionGridDim);
    std::vector<BedrockHostTerrainSampleV1> genSamples(kSectionColumns);
    if (hostApi->SampleTerrainGrid(0, originX, originZ, 1u, kSectionGridDim, genSamples.data()) == 0) return;

    double sumAbsErr = 0.0;
    int32_t maxAbsErr = 0;
    uint32_t waterMatch = 0u;
    uint32_t compared = 0u;
    int32_t s0x = 0, s0z = 0, s0RealY = 0, s0GenY = 0;
    int s0RealW = 0, s0GenW = 0;

    for (const auto& rc : cols) {
        const auto& gs = genSamples[rc.lz * kSectionGridDim + rc.lx];
        if ((gs.flags & BEDROCK_SAMPLE_FLAG_VALID) == 0u) continue;
        const bool genWater = ((gs.flags & BEDROCK_SAMPLE_FLAG_UNDERWATER) != 0u) && (gs.surfaceY < gs.seaLevel);
        const int32_t genTopY = genWater ? static_cast<int32_t>(gs.seaLevel) : static_cast<int32_t>(gs.surfaceY);
        const int32_t err = std::abs(rc.realY - genTopY);
        sumAbsErr += static_cast<double>(err);
        if (err > maxAbsErr) maxAbsErr = err;
        if (rc.realWater == genWater) ++waterMatch;
        if (compared == 0u) {
            s0x = originX + static_cast<int32_t>(rc.lx);
            s0z = originZ + static_cast<int32_t>(rc.lz);
            s0RealY = rc.realY; s0GenY = genTopY;
            s0RealW = rc.realWater ? 1 : 0; s0GenW = genWater ? 1 : 0;
        }
        ++compared;
    }
    if (compared > 0u) {
        const auto meta = HostWorldMeta();
        core::LogFormat(
            "INFO",
            "[HostGenParity] world=\"%s\" sec=(%d,%d) samples=%u avgAbsErrY=%.1f maxAbsErrY=%d waterMatch=%u/%u sample0=(%d,%d realY=%d genY=%d realW=%d genW=%d)",
            meta.levelName[0] ? meta.levelName : "unknown",
            realDl0Sec.key.secX, realDl0Sec.key.secZ,
            compared, sumAbsErr / static_cast<double>(compared), maxAbsErr,
            waterMatch, compared, s0x, s0z, s0RealY, s0GenY, s0RealW, s0GenW
        );
    }
}

void LodManager::WorkerLoop() {
    // Dedicated fast SQLite + greedy-meshing worker pool (NEVER blocks on HostWorldGen!)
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
            mDbQueueDepth.store(static_cast<uint32_t>(mLoadQueue.size()), std::memory_order_relaxed);
            dimId = mActiveDimId.load(std::memory_order_relaxed);
            if (!EnsureDatabaseOpenForDim(dimId)) {
                mInFlightKeys.erase(key);
                continue;
            }
        }

        LodSection sec{};
        const bool fromRealDb = mDatabase.GetSection(key, sec) && !sec.Empty();
        bool haveSection = fromRealDb;
        if (fromRealDb && key.detailLevel == 0u) {
            RunHostGenParityCheckIfNeeded(sec, dimId);
        }

        if (!haveSection) {
            const auto cfg = core::SettingsManager::Instance().Snapshot();
            const bool allowHostGen = cfg.enableHostWorldGen && (dimId == 0) &&
                ((mHostSamplerMask.load(std::memory_order_acquire) & (BEDROCK_HOST_SAMPLER_OVERWORLD | BEDROCK_HOST_SAMPLER_FLAT)) != 0u);
            if (allowHostGen) {
                if (mDatabase.GetGenSection(key, sec) && !sec.Empty()) {
                    haveSection = true;
                } else {
                    // Hand off cleanly to dedicated single-thread HostGenLoop (ZERO try_lock dropping!)
                    bool pushed = false;
                    {
                        std::lock_guard<std::mutex> slk(mStateMutex);
                        mInFlightKeys.erase(key);
                        if (mHostGenQueuedKeys.find(key) == mHostGenQueuedKeys.end() && mHostGenQueue.size() < 4096u) {
                            mHostGenQueuedKeys.insert(key);
                            mHostGenQueue.push_back(key);
                            mHostGenQueueDepth.store(static_cast<uint32_t>(mHostGenQueue.size()), std::memory_order_relaxed);
                            pushed = true;
                        }
                    }
                    if (pushed) mHostGenCv.notify_one();
                    continue;
                }
            }
        }

        if (!haveSection) {
            std::lock_guard<std::mutex> slk(mStateMutex);
            mInFlightKeys.erase(key);
            if ((mHostSamplerMask.load(std::memory_order_acquire) & (BEDROCK_HOST_SAMPLER_OVERWORLD | BEDROCK_HOST_SAMPLER_FLAT)) == 0u || dimId != 0) {
                mMissingDbKeys.insert(key);
            }
            continue;
        }

        SectionMeshResult mesh{};
        LodMesher::BuildSectionMesh(sec, mesh);
        if (mesh.opaqueQuads.empty() && mesh.waterQuads.empty()) {
            std::lock_guard<std::mutex> slk(mStateMutex);
            mInFlightKeys.erase(key);
            if (fromRealDb) mKnownRealSections.insert(key);
            continue;
        }

        ReadySectionUpload up{};
        up.key = key;
        up.quads.reserve(mesh.opaqueQuads.size() + mesh.waterQuads.size());
        up.quads.insert(up.quads.end(), mesh.opaqueQuads.begin(), mesh.opaqueQuads.end());
        up.quads.insert(up.quads.end(), mesh.waterQuads.begin(), mesh.waterQuads.end());
        std::memcpy(up.maxHeightMap, mesh.maxHeightMap, sizeof(up.maxHeightMap));

        {
            std::lock_guard<std::mutex> slk(mStateMutex);
            if (fromRealDb) mKnownRealSections.insert(key);
            const size_t maxReady = mLowVramTier.load(std::memory_order_relaxed) ? 64u : 256u;
            if (mReadyUploads.size() < maxReady) {
                mReadyUploads.push_back(std::move(up));
            } else {
                mInFlightKeys.erase(key);
            }
        }
    }
}

void LodManager::HostGenLoop() {
    // Dedicated single-thread HostWorldGen loop (THREAD_PRIORITY_BELOW_NORMAL):
    // Always selects nearest queued section to camera, uses multi-res coarse sampling on DL2..DL5
    // (4x faster on DL2/3, 16x faster on DL4/5), saves to gen_sections, meshes, and queues GPU upload.
    uint32_t genCounter = 0u;
    std::vector<BedrockHostTerrainSampleV1> coarseBuf;
    std::vector<BedrockHostTerrainSampleV1> full64(kSectionColumns);

    while (mRunning.load(std::memory_order_acquire)) {
        SectionKey key{};
        int32_t dimId = 0;
        uint32_t startEpoch = 0u;
        {
            std::unique_lock<std::mutex> ulk(mHostGenMutex);
            mHostGenCv.wait_for(ulk, std::chrono::milliseconds(120), [&]() {
                if (!mRunning.load(std::memory_order_acquire)) return true;
                std::lock_guard<std::mutex> slk(mStateMutex);
                return !mHostGenQueue.empty();
            });
        }
        if (!mRunning.load(std::memory_order_acquire)) break;

        {
            std::lock_guard<std::mutex> slk(mStateMutex);
            if (mHostGenQueue.empty()) continue;
            // Pick nearest-to-camera section in O(N) (guarantees concentric 360-degree fill even during flight)
            const float camX = mCamPos[0];
            const float camZ = mCamPos[2];
            size_t bestIdx = 0u;
            float  bestDist2 = 1e30f;
            for (size_t i = 0u; i < mHostGenQueue.size(); ++i) {
                const auto& k = mHostGenQueue[i];
                const float secB = static_cast<float>(kSectionGridDim << k.detailLevel);
                const float dx = (static_cast<float>(k.secX) + 0.5f) * secB - camX;
                const float dz = (static_cast<float>(k.secZ) + 0.5f) * secB - camZ;
                const float d2 = dx * dx + dz * dz;
                if (d2 < bestDist2) { bestDist2 = d2; bestIdx = i; }
            }
            key = mHostGenQueue[bestIdx];
            mHostGenQueue[bestIdx] = mHostGenQueue.back();
            mHostGenQueue.pop_back();
            mHostGenQueuedKeys.erase(key);
            mHostGenQueueDepth.store(static_cast<uint32_t>(mHostGenQueue.size()), std::memory_order_relaxed);
            dimId = mActiveDimId.load(std::memory_order_relaxed);
            startEpoch = mWorldEpoch.load(std::memory_order_acquire);
            if (mActiveWorld.worldKey.empty() || !EnsureDatabaseOpenForDim(dimId)) continue;
        }

        const auto cfg = core::SettingsManager::Instance().Snapshot();
        if (!cfg.enableHostWorldGen || dimId != 0 ||
            (mHostSamplerMask.load(std::memory_order_acquire) & (BEDROCK_HOST_SAMPLER_OVERWORLD | BEDROCK_HOST_SAMPLER_FLAT)) == 0u) {
            continue;
        }
        const BedrockHostApiV1* hostApi = QueryHostApi();
        if (hostApi == nullptr || hostApi->SampleTerrainGrid == nullptr) continue;

        // Multi-res coarse sampling for distant rings:
        //   DL0..DL1: 64x64 (quart-deduped to 16x16 / 32x32 inside BedrockInjector.dll)
        //   DL2..DL3: 32x32 (4x faster, bilinear height + nearest biome expansion to 64x64)
        //   DL4..DL5: 16x16 (16x faster, bilinear height + nearest biome expansion to 64x64)
        const uint32_t coarseDim  = (key.detailLevel >= 4u) ? 16u : ((key.detailLevel >= 2u) ? 32u : kSectionGridDim);
        const uint32_t stepBlocks = (kSectionGridDim << key.detailLevel) / coarseDim;
        const int32_t  originX    = key.secX * static_cast<int32_t>(kSectionGridDim << key.detailLevel);
        const int32_t  originZ    = key.secZ * static_cast<int32_t>(kSectionGridDim << key.detailLevel);

        coarseBuf.resize(static_cast<size_t>(coarseDim) * static_cast<size_t>(coarseDim));
        if (hostApi->SampleTerrainGrid(dimId, originX, originZ, stepBlocks, coarseDim, coarseBuf.data()) == 0) {
            continue;
        }
        if (mWorldEpoch.load(std::memory_order_acquire) != startEpoch) continue;

        ExpandCoarseSamplesTo64x64(coarseBuf.data(), coarseDim, full64.data());

        LodSection sec{};
        BuildSectionFromHostSamples(key, full64.data(), sec);
        if (sec.Empty()) continue;

        const bool lowVram = mLowVramTier.load(std::memory_order_relaxed);
        const uint64_t capMb = (cfg.hostGenCacheCapMb > 0)
            ? static_cast<uint64_t>(cfg.hostGenCacheCapMb)
            : (lowVram ? 128ull : 512ull);
        if (mDatabase.PutGenSection(sec, capMb * 1024ull * 1024ull)) {
            mCachedGenSectionCount.fetch_add(1u, std::memory_order_relaxed);
        }

        SectionMeshResult mesh{};
        LodMesher::BuildSectionMesh(sec, mesh);
        if (!mesh.opaqueQuads.empty() || !mesh.waterQuads.empty()) {
            ReadySectionUpload up{};
            up.key = key;
            up.quads.reserve(mesh.opaqueQuads.size() + mesh.waterQuads.size());
            up.quads.insert(up.quads.end(), mesh.opaqueQuads.begin(), mesh.opaqueQuads.end());
            up.quads.insert(up.quads.end(), mesh.waterQuads.begin(), mesh.waterQuads.end());
            std::memcpy(up.maxHeightMap, mesh.maxHeightMap, sizeof(up.maxHeightMap));

            std::lock_guard<std::mutex> slk(mStateMutex);
            if (mWorldEpoch.load(std::memory_order_acquire) == startEpoch) {
                const size_t maxReady = lowVram ? 64u : 256u;
                if (mReadyUploads.size() < maxReady) {
                    mInFlightKeys.insert(key);
                    mReadyUploads.push_back(std::move(up));
                }
            }
        }

        // Gentle pacing: yield briefly every 4 sections (1ms desktop, 2ms LowVram4GB) so Minecraft stays hitch-free
        if ((++genCounter & 3u) == 0u) {
            ::Sleep(lowVram ? 2u : 1u);
        }
    }
}

void LodManager::BuildParentDetailLevels(LodDatabase& bgDb, uint32_t curEpoch, bool rebuildChangedParents) {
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
            if (!rebuildChangedParents && bgDb.HasSection(pk)) continue;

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
                    for (const auto& s : parentBatch) bgDb.DeleteGenSection(s.key);
                    {
                        std::lock_guard<std::mutex> slk(mStateMutex);
                        for (const auto& s : parentBatch) {
                            mMissingDbKeys.erase(s.key);
                            mKnownRealSections.insert(s.key);
                            if (mInFlightKeys.insert(s.key).second) {
                                mLoadQueue.push_front(s.key);
                            }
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
            for (const auto& s : parentBatch) bgDb.DeleteGenSection(s.key);
            {
                std::lock_guard<std::mutex> slk(mStateMutex);
                for (const auto& s : parentBatch) {
                    mMissingDbKeys.erase(s.key);
                    mKnownRealSections.insert(s.key);
                    if (mInFlightKeys.insert(s.key).second) {
                        mLoadQueue.push_front(s.key);
                    }
                }
            }
            parentBatch.clear();
            mWorkerCv.notify_all();
        }
    }
}

void LodManager::RebuildAncestorParents(LodDatabase& bgDb, uint32_t curEpoch, const std::vector<SectionKey>& changedDl0) {
    if (changedDl0.empty()) return;
    std::vector<SectionKey> curChanged = changedDl0;
    for (uint8_t childDl = 0u; childDl <= 3u && !curChanged.empty(); ++childDl) {
        if (!mRunning.load(std::memory_order_acquire) ||
            mWorldEpoch.load(std::memory_order_acquire) != curEpoch) {
            return;
        }
        const uint8_t parentDl = static_cast<uint8_t>(childDl + 1u);
        std::unordered_set<SectionKey, SectionKeyHash> parentKeys;
        for (const auto& ck : curChanged) {
            parentKeys.insert(SectionKey{ parentDl, FloorDiv2(ck.secX), FloorDiv2(ck.secZ) });
        }
        std::vector<LodSection> parentBatch;
        std::vector<SectionKey> nextChanged;
        parentBatch.reserve(parentKeys.size());
        for (const auto& pk : parentKeys) {
            LodSection childSecs[4];
            const LodSection* childPtrs[4]{};
            for (int32_t qz = 0; qz < 2; ++qz) {
                for (int32_t qx = 0; qx < 2; ++qx) {
                    const SectionKey ck{ childDl, pk.secX * 2 + qx, pk.secZ * 2 + qz };
                    const size_t qIdx = static_cast<size_t>(qz * 2 + qx);
                    if (bgDb.GetSection(ck, childSecs[qIdx]) && !childSecs[qIdx].Empty()) {
                        childPtrs[qIdx] = &childSecs[qIdx];
                    }
                }
            }
            LodSection pSec{};
            ColumnBuilder::Downsample2x2(parentDl, pk.secX, pk.secZ, childPtrs, pSec);
            if (!pSec.Empty()) {
                nextChanged.push_back(pk);
                parentBatch.push_back(std::move(pSec));
            }
        }
        if (!parentBatch.empty()) {
            bgDb.PutSectionsBatch(parentBatch);
            for (const auto& s : parentBatch) bgDb.DeleteGenSection(s.key);
            {
                std::lock_guard<std::mutex> slk(mStateMutex);
                for (const auto& s : parentBatch) {
                    mMissingDbKeys.erase(s.key);
                    mKnownRealSections.insert(s.key);
                    if (mInFlightKeys.insert(s.key).second) {
                        mLoadQueue.push_front(s.key);
                    }
                }
            }
            mWorkerCv.notify_all();
        }
        curChanged = std::move(nextChanged);
    }
}

void LodManager::SeederLoop() {
    // Live-safe background LevelDB seeder:
    //  - On world switch (epochChanged): outward spiral scan of all LevelDB chunks -> DL0..DL4.
    //  - On incremental trigger (incDue, debounced 4s): ONLY updates dirty DL0 keys notified by
    //    NotifyLiveChunkBuilt/BlockChanged + their ancestor parents (ZERO full-DB rescan!).
    uint32_t lastEpoch = 0u;
    while (mRunning.load(std::memory_order_acquire)) {
        const auto cfg = core::SettingsManager::Instance().Snapshot();
        if (!cfg.enableBackgroundSeeder) {
            ::Sleep(500u);
            continue;
        }

        const uint32_t curEpoch = mWorldEpoch.load(std::memory_order_acquire);
        const uint64_t nowMs    = ::GetTickCount64();
        const bool epochChanged = (curEpoch != lastEpoch);
        const bool incDue       = mIncrementalSeedNeeded.load(std::memory_order_acquire) &&
                                  (nowMs - mLastIncrementalSeedMs.load(std::memory_order_relaxed) >= 4000ull);
        if (!epochChanged && !incDue) {
            ::Sleep(400u);
            continue;
        }
        lastEpoch = curEpoch;
        mIncrementalSeedNeeded.store(false, std::memory_order_release);
        mLastIncrementalSeedMs.store(nowMs, std::memory_order_relaxed);

        bedrock::ActiveWorldInfo world{};
        int32_t dimId = 0;
        float camX = 0.0f, camZ = 0.0f;
        std::vector<SectionKey> dirtyOnly;
        {
            std::lock_guard<std::mutex> slk(mStateMutex);
            world = mActiveWorld;
            dimId = mActiveDimId.load(std::memory_order_relaxed);
            camX  = mCamPos[0];
            camZ  = mCamPos[2];
            if (!epochChanged) {
                for (auto it = mDirtyLiveDl0Sections.begin(); it != mDirtyLiveDl0Sections.end() && dirtyOnly.size() < 64u; ) {
                    dirtyOnly.push_back(*it);
                    it = mDirtyLiveDl0Sections.erase(it);
                }
            } else {
                mDirtyLiveDl0Sections.clear();
            }
        }
        if (!world.isLocalSave || world.worldDir.empty() || world.worldKey.empty() || dimId < 0) continue;
        if (!epochChanged && dirtyOnly.empty()) continue;

        LodDatabase bgDb;
        if (!bgDb.Open(core::GetLodCacheDir(), world.worldKey, dimId, mLowVramTier.load(std::memory_order_relaxed))) {
            continue;
        }

        // Targeted incremental pass: only inspect dirty DL0 keys (never re-scan all 202 SSTables!)
        if (!epochChanged) {
            std::vector<SectionKey> pendingDirty;
            for (const auto& dk : dirtyOnly) {
                if (!bgDb.HasSection(dk)) pendingDirty.push_back(dk);
            }
            if (pendingDirty.empty()) {
                bgDb.Close();
                continue;
            }
            BedrockLevelDbReader reader;
            if (!reader.OpenReadOnly(world.worldDir)) {
                bgDb.Close();
                continue;
            }
            std::vector<LodSection> batchWrite;
            std::vector<SectionKey> writtenDl0;
            for (const auto& dk : pendingDirty) {
                if (!mRunning.load(std::memory_order_acquire) || mWorldEpoch.load(std::memory_order_acquire) != curEpoch) break;
                ChunkColumns16x16 cols[16];
                const ChunkColumns16x16* ptrs[16]{};
                for (int32_t lz = 0; lz < 4; ++lz) {
                    for (int32_t lx = 0; lx < 4; ++lx) {
                        DecodedChunk dec{};
                        if (reader.ReadChunk(dimId, dk.secX * 4 + lx, dk.secZ * 4 + lz, dec)) {
                            const uint32_t slot = static_cast<uint32_t>(lz * 4 + lx);
                            ColumnBuilder::BuildChunkColumns(dec, cols[slot]);
                            ptrs[slot] = &cols[slot];
                            mSeededChunksTotal.fetch_add(1u, std::memory_order_relaxed);
                        }
                    }
                }
                LodSection sec0{};
                ColumnBuilder::AssembleSectionDL0(dk.secX, dk.secZ, ptrs, sec0);
                if (!sec0.Empty()) {
                    writtenDl0.push_back(dk);
                    batchWrite.push_back(std::move(sec0));
                }
                ::Sleep(1u);
            }
            if (!batchWrite.empty()) {
                bgDb.PutSectionsBatch(batchWrite);
                for (const auto& s : batchWrite) bgDb.DeleteGenSection(s.key);
                {
                    std::lock_guard<std::mutex> slk(mStateMutex);
                    for (const auto& s : batchWrite) {
                        mMissingDbKeys.erase(s.key);
                        mKnownRealSections.insert(s.key);
                        if (mInFlightKeys.insert(s.key).second) {
                            mLoadQueue.push_front(s.key);
                        }
                    }
                }
                mWorkerCv.notify_all();
                RebuildAncestorParents(bgDb, curEpoch, writtenDl0);
            }
            mCachedSectionCount.store(static_cast<uint32_t>(bgDb.TotalSectionCount()), std::memory_order_relaxed);
            mCachedGenSectionCount.store(static_cast<uint32_t>(bgDb.TotalGenSectionCount()), std::memory_order_relaxed);
            mLastIncrementalSeedMs.store(::GetTickCount64(), std::memory_order_relaxed);
            bgDb.Close();
            continue;
        }

        BedrockLevelDbReader reader;
        if (!reader.OpenReadOnly(world.worldDir)) {
            bgDb.Close();
            continue;
        }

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

        mSeederQueueDepth.store(static_cast<uint32_t>(spiral.size()), std::memory_order_relaxed);
        std::vector<LodSection> batchWrite;
        uint32_t seededDl0SinceDownsample = 0u;
        uint32_t totalNewDl0ThisRun = 0u;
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
                ++totalNewDl0ThisRun;
                if (batchWrite.size() >= 16u) {
                    bgDb.PutSectionsBatch(batchWrite);
                    for (const auto& s : batchWrite) bgDb.DeleteGenSection(s.key);
                    {
                        std::lock_guard<std::mutex> slk(mStateMutex);
                        for (const auto& s : batchWrite) {
                            mMissingDbKeys.erase(s.key);
                            mKnownRealSections.insert(s.key);
                            if (mInFlightKeys.insert(s.key).second) {
                                mLoadQueue.push_front(s.key);
                            }
                        }
                    }
                    batchWrite.clear();
                    mWorkerCv.notify_all();
                }
                if (seededDl0SinceDownsample >= 64u) {
                    seededDl0SinceDownsample = 0u;
                    BuildParentDetailLevels(bgDb, curEpoch, true);
                }
            }
            ::Sleep(2u); // Gentle CPU pacing so Minecraft maintains 100% smooth frametimes
        }
        if (!batchWrite.empty()) {
            bgDb.PutSectionsBatch(batchWrite);
            for (const auto& s : batchWrite) bgDb.DeleteGenSection(s.key);
            {
                std::lock_guard<std::mutex> slk(mStateMutex);
                for (const auto& s : batchWrite) {
                    mMissingDbKeys.erase(s.key);
                    mKnownRealSections.insert(s.key);
                    if (mInFlightKeys.insert(s.key).second) {
                        mLoadQueue.push_front(s.key);
                    }
                }
            }
            batchWrite.clear();
            mWorkerCv.notify_all();
        }
        if (mRunning.load(std::memory_order_acquire) && mWorldEpoch.load(std::memory_order_acquire) == curEpoch) {
            BuildParentDetailLevels(bgDb, curEpoch, totalNewDl0ThisRun > 0u);
        }
        mSeederQueueDepth.store(0u, std::memory_order_relaxed);
        mCachedSectionCount.store(static_cast<uint32_t>(bgDb.TotalSectionCount()), std::memory_order_relaxed);
        mCachedGenSectionCount.store(static_cast<uint32_t>(bgDb.TotalGenSectionCount()), std::memory_order_relaxed);
        mLastIncrementalSeedMs.store(::GetTickCount64(), std::memory_order_relaxed);
        bgDb.Close();
    }
}

} // namespace bedrocklod::lod
