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

inline int32_t FloorDivN(int32_t v, int32_t d) noexcept {
    return (v >= 0) ? (v / d) : -(((-v) + (d - 1)) / d);
}

// Pure 64-bit spatial hash (splitmix64) for deterministic biome canopy placement
inline uint64_t HashCell2D(uint64_t seed, int64_t cx, int64_t cz) noexcept {
    uint64_t h = seed ^ (static_cast<uint64_t>(cx) * 0x9E3779B97F4A7C15ull) ^ (static_cast<uint64_t>(cz) * 0xBF58476D1CE4E5B9ull);
    h = (h ^ (h >> 30u)) * 0xBF58476D1CE4E5B9ull;
    h = (h ^ (h >> 27u)) * 0x94D049BB133111EBull;
    return h ^ (h >> 31u);
}

inline float ComputeViewWeightedDist(
    float secCx, float secCz,
    float camX,  float camZ,
    float fwdX,  float fwdZ
) noexcept {
    const float dx = secCx - camX;
    const float dz = secCz - camZ;
    const float dist = std::hypot(dx, dz);
    if (dist < 1e-3f) return 0.0f;
    const float ndot = std::clamp((dx * fwdX + dz * fwdZ) / dist, -1.0f, 1.0f);
    return dist * (1.35f - 0.55f * ndot); // Forward cone: 0.80x; behind camera: 1.90x
}

struct TreeBiomeProfile {
    float    cellProb;     // Probability per tree-grid cell
    uint8_t  minH, maxH;   // Canopy top offset above ground
    uint8_t  thick;        // Canopy leaf thickness
    uint8_t  radiusBlocks; // Canopy radius in blocks
    uint8_t  r, g, b;      // Base canopy RGB
    uint8_t  altR, altG, altB; // Secondary / snowy cap RGB
    uint8_t  altProbPct;   // % chance of secondary tint (e.g. birch in oak forest, snow on spruce)
};

constexpr TreeBiomeProfile GetTreeBiomeProfile(uint8_t treeKind) noexcept {
    switch (treeKind) {
    case 1u:  return { 0.018f, 5u,  7u, 2u, 2u,  68u, 118u,  44u,  88u, 134u,  54u, 15u }; // Plains / Meadow (very sparse)
    case 2u:  return { 0.340f, 5u,  7u, 3u, 2u,  58u, 108u,  36u,  94u, 138u,  62u, 22u }; // Forest / Flower Forest (oak + birch)
    case 3u:  return { 0.300f, 5u,  8u, 3u, 2u,  94u, 138u,  64u, 112u, 152u,  78u, 20u }; // Birch Forest
    case 4u:  return { 0.680f, 6u,  9u, 4u, 3u,  42u,  78u,  28u,  56u,  92u,  36u, 25u }; // Dark Forest (dense overlapping canopy)
    case 5u:  return { 0.400f, 7u, 12u, 4u, 2u,  48u,  82u,  54u,  60u,  96u,  64u, 20u }; // Taiga / Old Growth Spruce
    case 6u:  return { 0.640f, 8u, 16u, 5u, 3u,  46u, 126u,  32u,  66u, 148u,  42u, 25u }; // Jungle / Bamboo Jungle
    case 7u:  return { 0.110f, 5u,  7u, 2u, 3u, 126u, 126u,  52u, 142u, 136u,  62u, 20u }; // Savanna (sparse flat acacia)
    case 8u:  return { 0.260f, 5u,  8u, 3u, 3u, 244u, 167u, 193u, 250u, 194u, 212u, 35u }; // Cherry Grove (pastel pink!)
    case 9u:  return { 0.340f, 5u,  8u, 3u, 3u,  72u,  94u,  48u,  58u,  80u,  44u, 25u }; // Swamp / Mangrove
    case 10u: return { 0.620f, 6u,  9u, 4u, 3u, 122u, 128u, 118u, 108u, 114u, 106u, 30u }; // Pale Garden (desaturated pale oak)
    case 11u: return { 0.380f, 7u, 11u, 4u, 2u,  54u,  86u,  64u, 218u, 232u, 240u, 35u }; // Snowy Taiga / Grove (frost-capped spruce)
    default:  return { 0.0f,   0u,  0u, 0u, 0u,   0u,   0u,   0u,   0u,   0u,   0u,  0u };
    }
}

struct SynthCanopyHit {
    bool    active = false;
    int32_t topY   = 0;
    uint8_t thick  = 2u;
    uint8_t r = 0u, g = 0u, b = 0u;
};

// Pure deterministic biome tree canopy synthesis for unexplored HostWorldGen LOD sections (DL0..DL3).
SynthCanopyHit EvaluateDeterministicCanopy(
    uint64_t worldSeed,
    uint8_t  detailLevel,
    int32_t  wx,
    int32_t  wz,
    int32_t  groundY,
    uint8_t  treeKind
) noexcept {
    SynthCanopyHit out{};
    if (treeKind == 0u || detailLevel > 3u) return out;
    const TreeBiomeProfile prof = GetTreeBiomeProfile(treeKind);
    if (prof.cellProb <= 0.0f) return out;

    auto applyJitter = [](uint8_t baseC, uint64_t h, uint32_t shift) noexcept -> uint8_t {
        const int delta = static_cast<int>((h >> shift) & 31u) - 16; // +-8% value variation
        const int scaled = static_cast<int>(baseC) + (static_cast<int>(baseC) * delta) / 200;
        return static_cast<uint8_t>(std::clamp(scaled, 12, 255));
    };

    if (detailLevel <= 1u) {
        // DL0 (1 blk/col) & DL1 (2 blk/col): 3x3 neighborhood of deterministic tree cells with rounded crowns
        const int32_t cellSpan = (detailLevel == 0u) ? 5 : 6;
        const int32_t cx0 = FloorDivN(wx, cellSpan);
        const int32_t cz0 = FloorDivN(wz, cellSpan);
        const uint32_t thresh = static_cast<uint32_t>(prof.cellProb * 65535.0f);

        for (int32_t dz = -1; dz <= 1; ++dz) {
            for (int32_t dx = -1; dx <= 1; ++dx) {
                const int32_t cx = cx0 + dx;
                const int32_t cz = cz0 + dz;
                const uint64_t h = HashCell2D(worldSeed, cx, cz);
                if ((h & 0xFFFFu) >= thresh) continue;

                const int32_t tx = cx * cellSpan + static_cast<int32_t>((h >> 16u) % static_cast<uint64_t>(cellSpan));
                const int32_t tz = cz * cellSpan + static_cast<int32_t>((h >> 24u) % static_cast<uint64_t>(cellSpan));
                const int32_t ox = wx - tx;
                const int32_t oz = wz - tz;
                const int32_t r  = static_cast<int32_t>(prof.radiusBlocks) + ((detailLevel == 1u) ? 1 : 0);
                const int32_t d2 = ox * ox + oz * oz;
                if (d2 > r * r) continue;

                const uint32_t spanH = std::max<uint32_t>(1u, static_cast<uint32_t>(prof.maxH - prof.minH + 1u));
                const int32_t  treeH = static_cast<int32_t>(prof.minH) + static_cast<int32_t>((h >> 32u) % spanH);
                const int32_t  domeDrop = (treeKind == 5u || treeKind == 11u) ? ((d2 + 1) / 2) : (d2 / 3);
                const int32_t  candTop  = groundY + std::max(2, treeH - domeDrop);
                if (!out.active || candTop > out.topY) {
                    const bool useAlt = (((h >> 40u) % 100u) < prof.altProbPct) ||
                                        (treeKind == 11u && d2 <= 1); // Frost peak on snowy spruce
                    const uint8_t br = useAlt ? prof.altR : prof.r;
                    const uint8_t bg = useAlt ? prof.altG : prof.g;
                    const uint8_t bb = useAlt ? prof.altB : prof.b;
                    out.active = true;
                    out.topY   = candTop;
                    out.thick  = prof.thick;
                    out.r      = applyJitter(br, h, 48u);
                    out.g      = applyJitter(bg, h, 52u);
                    out.b      = applyJitter(bb, h, 56u);
                }
            }
        }
        return out;
    }

    // DL2 (4 blk/col) & DL3 (8 blk/col): macro canopy blobs so distant forest hills read as textured tree cover
    const int32_t step = 1 << detailLevel;
    const int32_t cx   = FloorDivN(wx, step);
    const int32_t cz   = FloorDivN(wz, step);
    const uint64_t h   = HashCell2D(worldSeed ^ 0x517CC1B727220A95ull, cx, cz);
    const float macroProb = std::min(0.92f, prof.cellProb * 1.25f);
    if ((h & 0xFFFFu) < static_cast<uint32_t>(macroProb * 65535.0f)) {
        const uint32_t spanH = std::max<uint32_t>(1u, static_cast<uint32_t>(prof.maxH - prof.minH + 1u));
        const int32_t  treeH = static_cast<int32_t>(prof.minH) + static_cast<int32_t>((h >> 24u) % spanH);
        const bool useAlt = (((h >> 36u) % 100u) < prof.altProbPct);
        const uint8_t br = useAlt ? prof.altR : prof.r;
        const uint8_t bg = useAlt ? prof.altG : prof.g;
        const uint8_t bb = useAlt ? prof.altB : prof.b;
        out.active = true;
        out.topY   = groundY + std::max(3, treeH - 1);
        out.thick  = static_cast<uint8_t>(std::min<int32_t>(6, std::max<int32_t>(3, treeH - 2)));
        out.r      = applyJitter(br, h, 44u);
        out.g      = applyJitter(bg, h, 48u);
        out.b      = applyJitter(bb, h, 52u);
    }
    return out;
}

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
    uint64_t                          worldSeed,
    LodSection&                       outSec
) noexcept {
    outSec = {};
    outSec.key = key;
    outSec.spans.reserve(kSectionColumns * 3u);

    const int32_t step    = 1 << key.detailLevel;
    const int32_t originX = key.secX * static_cast<int32_t>(kSectionGridDim << key.detailLevel);
    const int32_t originZ = key.secZ * static_cast<int32_t>(kSectionGridDim << key.detailLevel);

    // IMPORTANT: Push spans TOP-DOWN (matching ColumnBuilder.cpp) so spans[0] is always the topmost
    // surface and LodMesher's 2D greedy rectangle merger compresses dry-land, canopy & water surfaces cleanly.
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
                // Check local slope so sheer cliffs stay rocky instead of growing trees
                int32_t maxSlope = 0;
                if (x > 0u) maxSlope = std::max(maxSlope, std::abs(static_cast<int32_t>(samples[col - 1u].surfaceY) - surfY));
                if (x + 1u < kSectionGridDim) maxSlope = std::max(maxSlope, std::abs(static_cast<int32_t>(samples[col + 1u].surfaceY) - surfY));
                if (z > 0u) maxSlope = std::max(maxSlope, std::abs(static_cast<int32_t>(samples[col - kSectionGridDim].surfaceY) - surfY));
                if (z + 1u < kSectionGridDim) maxSlope = std::max(maxSlope, std::abs(static_cast<int32_t>(samples[col + kSectionGridDim].surfaceY) - surfY));

                int32_t topYForHeightmap = surfY;
                const uint8_t treeKind = static_cast<uint8_t>((s.flags >> 4u) & 0x0Fu);
                if (treeKind != 0u && (s.flags & BEDROCK_SAMPLE_FLAG_FLAT) == 0u && maxSlope <= (3 * step)) {
                    const int32_t wx = originX + static_cast<int32_t>(x) * step;
                    const int32_t wz = originZ + static_cast<int32_t>(z) * step;
                    const SynthCanopyHit tree = EvaluateDeterministicCanopy(worldSeed, key.detailLevel, wx, wz, surfY, treeKind);
                    if (tree.active && tree.topY > surfY + 1) {
                        const int32_t clampedTop = std::min(tree.topY, 384);
                        const uint32_t canopyH   = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(tree.thick), 1, clampedTop - surfY));
                        outSec.spans.push_back(ColumnSpan::Make(
                            clampedTop, canopyH, 15u, 0u,
                            static_cast<uint8_t>(kSpanFlagSolid | kSpanFlagFoliage),
                            tree.r, tree.g, tree.b, 0u
                        ));
                        topYForHeightmap = clampedTop;
                    }
                }

                // Dry surface cap, then subsurface solid cliff skirt underneath
                const int32_t skirtBot = ((s.flags & BEDROCK_SAMPLE_FLAG_FLAT) != 0u)
                    ? kWorldMinY
                    : std::max(kWorldMinY, std::min(surfY - 14, seaY - 12));
                const int32_t totalH = std::max(1, surfY - skirtBot + 1);
                const uint8_t groundSky = (topYForHeightmap > surfY) ? 10u : 15u;
                outSec.spans.push_back(ColumnSpan::Make(
                    surfY, static_cast<uint32_t>(std::min(totalH, 2)), groundSky, 0u, static_cast<uint8_t>(kSpanFlagSolid),
                    r, g, b, (s.surfaceClass == BEDROCK_SURFACE_GRASS) ? 2u : 0u
                ));
                if (totalH > 2) {
                    const uint8_t sr = static_cast<uint8_t>((static_cast<uint32_t>(r) * 55u + 115u * 45u) / 100u);
                    const uint8_t sg = static_cast<uint8_t>((static_cast<uint32_t>(g) * 55u + 112u * 45u) / 100u);
                    const uint8_t sb = static_cast<uint8_t>((static_cast<uint32_t>(b) * 55u + 108u * 45u) / 100u);
                    outSec.spans.push_back(ColumnSpan::Make(
                        surfY - 2, static_cast<uint32_t>(totalH - 2), 10u, 0u, static_cast<uint8_t>(kSpanFlagSolid),
                        sr, sg, sb, 1u
                    ));
                }
                outSec.maxHeightMap[col] = static_cast<uint16_t>(std::clamp(topYForHeightmap - kWorldMinY, 0, 1023));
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
    const uint32_t genPoolMax  = std::clamp(hw / 3u, 2u, 4u);
    mAllowedGenWorkers.store(lowVramTier ? 2u : genPoolMax, std::memory_order_release);

    mWorkers.reserve(workerCount);
    for (uint32_t i = 0u; i < workerCount; ++i) {
        mWorkers.emplace_back([this]() {
            ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            WorkerLoop();
        });
    }
    mHostGenThreads.reserve(genPoolMax);
    for (uint32_t i = 0u; i < genPoolMax; ++i) {
        mHostGenThreads.emplace_back([this, i]() {
            ::SetThreadPriority(::GetCurrentThread(), mLowVramTier.load(std::memory_order_relaxed) ? THREAD_PRIORITY_LOWEST : THREAD_PRIORITY_BELOW_NORMAL);
            HostGenLoop(i);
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
    core::LogFormat("INFO", "[LodManager] Started workers=%u hostGenPool=%u (active=%u tier=%s)",
                    workerCount, genPoolMax, mAllowedGenWorkers.load(std::memory_order_relaxed),
                    lowVramTier ? "LowVram4GB" : "Desktop8GB+");
}

void LodManager::Stop() noexcept {
    if (!mRunning.exchange(false, std::memory_order_acq_rel)) return;
    mWorkerCv.notify_all();
    mHostGenCv.notify_all();
    for (auto& th : mWorkers) {
        if (th.joinable()) th.join();
    }
    mWorkers.clear();
    for (auto& th : mHostGenThreads) {
        if (th.joinable()) th.join();
    }
    mHostGenThreads.clear();
    if (mPollerThread.joinable()) mPollerThread.join();
    if (mSeederThread.joinable()) mSeederThread.join();
    {
        std::lock_guard<std::mutex> wlk(mGenWriteMutex);
        FlushPendingGenWritesLocked(true);
    }
    mDatabase.Close();
}

void LodManager::OnTierChanged(bool lowVramTier) noexcept {
    const uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
    const uint32_t genPoolMax = std::clamp(hw / 3u, 2u, 4u);
    mLowVramTier.store(lowVramTier, std::memory_order_release);
    mAllowedGenWorkers.store(lowVramTier ? 2u : genPoolMax, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        mInFlightKeys.clear();
        mLoadQueue.clear();
        mReadyUploads.clear();
        mDbQueueDepth.store(0u, std::memory_order_relaxed);
        mLastRingCx = 0x7FFFFFFF;
        mLastRingCz = 0x7FFFFFFF;
    }
    mWorkerCv.notify_all();
    mHostGenCv.notify_all();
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
        std::lock_guard<std::mutex> wlk(mGenWriteMutex);
        mPendingGenDbWrites.clear();
    }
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
        {
            std::lock_guard<std::mutex> wlk(mGenWriteMutex);
            mPendingGenDbWrites.clear();
        }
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
        std::lock_guard<std::mutex> wlk(mGenWriteMutex);
        mPendingGenDbWrites.clear();
    }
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
                const float effDist = ComputeViewWeightedDist(cxW, czW, camPos[0], camPos[2], mCamFwdXZ[0], mCamFwdXZ[1]);
                ringCands.push_back(RingCand{ effDist, SectionKey{ dl, cSx + dx, cSz + dz } });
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
    const float camFwdXZ[2],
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
        if (camFwdXZ != nullptr) {
            const float fl = std::hypot(camFwdXZ[0], camFwdXZ[1]);
            if (fl > 1e-4f) {
                mCamFwdXZ[0] = camFwdXZ[0] / fl;
                mCamFwdXZ[1] = camFwdXZ[1] / fl;
            }
        }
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

void LodManager::FlushPendingGenWritesLocked(bool force) noexcept {
    if (mPendingGenDbWrites.empty()) return;
    const uint64_t nowMs = ::GetTickCount64();
    if (!force && mPendingGenDbWrites.size() < 12u && (nowMs - mLastGenFlushMs) < 250ull) return;
    const auto cfg = core::SettingsManager::Instance().Snapshot();
    const bool lowVram = mLowVramTier.load(std::memory_order_relaxed);
    const uint64_t capMb = (cfg.hostGenCacheCapMb > 0)
        ? static_cast<uint64_t>(cfg.hostGenCacheCapMb)
        : (lowVram ? 128ull : 512ull);
    std::vector<LodSection> batch;
    batch.swap(mPendingGenDbWrites);
    mLastGenFlushMs = nowMs;
    if (mDatabase.PutGenSectionsBatch(batch, capMb * 1024ull * 1024ull) > 0u) {
        mCachedGenSectionCount.store(static_cast<uint32_t>(mDatabase.TotalGenSectionCount()), std::memory_order_relaxed);
    }
}

void LodManager::HostGenLoop(uint32_t workerIndex) {
    // Multi-threaded lock-free HostWorldGen pool:
    //   - Desktop8GB+: 2..4 threads @ THREAD_PRIORITY_BELOW_NORMAL (0 Sleep per section!)
    //   - LowVram4GB : 2 threads @ THREAD_PRIORITY_LOWEST (Sleep(1) every 8 sections)
    //   - View-cone weighted priority: sections in front of the camera pop in 2x-3x faster.
    //   - Multi-res strides: DL0=64(quart-dedup 16x16), DL1..DL3=16x16, DL4..DL5=8x8 (<=256 lock-free queries/section!).
    uint32_t genCounter = 0u;
    std::vector<BedrockHostTerrainSampleV1> coarseBuf;
    std::vector<BedrockHostTerrainSampleV1> full64(kSectionColumns);

    while (mRunning.load(std::memory_order_acquire)) {
        if (workerIndex >= mAllowedGenWorkers.load(std::memory_order_acquire)) {
            ::Sleep(150u);
            continue;
        }
        const bool lowVramNow = mLowVramTier.load(std::memory_order_relaxed);
        ::SetThreadPriority(::GetCurrentThread(), lowVramNow ? THREAD_PRIORITY_LOWEST : THREAD_PRIORITY_BELOW_NORMAL);

        SectionKey key{};
        int32_t  dimId      = 0;
        uint32_t startEpoch = 0u;
        uint64_t worldSeed  = 0ull;
        {
            std::unique_lock<std::mutex> ulk(mHostGenMutex);
            mHostGenCv.wait_for(ulk, std::chrono::milliseconds(100), [&]() {
                if (!mRunning.load(std::memory_order_acquire)) return true;
                if (workerIndex >= mAllowedGenWorkers.load(std::memory_order_acquire)) return true;
                std::lock_guard<std::mutex> slk(mStateMutex);
                return !mHostGenQueue.empty();
            });
        }
        if (!mRunning.load(std::memory_order_acquire)) break;
        if (workerIndex >= mAllowedGenWorkers.load(std::memory_order_acquire)) continue;

        {
            std::lock_guard<std::mutex> slk(mStateMutex);
            if (mHostGenQueue.empty()) {
                std::lock_guard<std::mutex> wlk(mGenWriteMutex);
                FlushPendingGenWritesLocked(true);
                continue;
            }
            // Pick lowest view-cone weighted distance (front-of-camera first, concentric radial fill)
            const float camX = mCamPos[0];
            const float camZ = mCamPos[2];
            const float fwdX = mCamFwdXZ[0];
            const float fwdZ = mCamFwdXZ[1];
            size_t bestIdx   = 0u;
            float  bestScore = 1e30f;
            for (size_t i = 0u; i < mHostGenQueue.size(); ++i) {
                const auto& k = mHostGenQueue[i];
                const float secB = static_cast<float>(kSectionGridDim << k.detailLevel);
                const float cxW  = (static_cast<float>(k.secX) + 0.5f) * secB;
                const float czW  = (static_cast<float>(k.secZ) + 0.5f) * secB;
                const float sc   = ComputeViewWeightedDist(cxW, czW, camX, camZ, fwdX, fwdZ);
                if (sc < bestScore) { bestScore = sc; bestIdx = i; }
            }
            key = mHostGenQueue[bestIdx];
            mHostGenQueue[bestIdx] = mHostGenQueue.back();
            mHostGenQueue.pop_back();
            mHostGenQueuedKeys.erase(key);
            mHostGenQueueDepth.store(static_cast<uint32_t>(mHostGenQueue.size()), std::memory_order_relaxed);
            dimId      = mActiveDimId.load(std::memory_order_relaxed);
            startEpoch = mWorldEpoch.load(std::memory_order_acquire);
            worldSeed  = static_cast<uint64_t>(mHostMeta.randomSeed);
            if (mActiveWorld.worldKey.empty() || !EnsureDatabaseOpenForDim(dimId)) continue;
        }

        const auto cfg = core::SettingsManager::Instance().Snapshot();
        if (!cfg.enableHostWorldGen || dimId != 0 ||
            (mHostSamplerMask.load(std::memory_order_acquire) & (BEDROCK_HOST_SAMPLER_OVERWORLD | BEDROCK_HOST_SAMPLER_FLAT)) == 0u) {
            continue;
        }
        const BedrockHostApiV1* hostApi = QueryHostApi();
        if (hostApi == nullptr || hostApi->SampleTerrainGrid == nullptr) continue;

        // Multi-res coarse sampling (<= 256 lock-free Mojang queries per section across ALL detail levels!):
        //   DL0     : 64x64 (quart-deduped to 16x16 = 256 queries inside BedrockInjector.dll)
        //   DL1..DL3: 16x16 (256 queries, 4x faster on DL1..DL3!)
        //   DL4..DL5:  8x8  ( 64 queries, 4x faster on DL4..DL5!)
        const uint32_t coarseDim  = (key.detailLevel == 0u) ? kSectionGridDim : ((key.detailLevel <= 3u) ? 16u : 8u);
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
        BuildSectionFromHostSamples(key, full64.data(), worldSeed, sec);
        if (sec.Empty()) continue;

        // Greedy mesh immediately for fast GPU upload, then enqueue batched SQLite persistence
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
                const size_t maxReady = lowVramNow ? 64u : 256u;
                if (mReadyUploads.size() < maxReady) {
                    mInFlightKeys.insert(key);
                    mReadyUploads.push_back(std::move(up));
                }
            }
        }

        // Batched SQLite WAL persistence (flushes every 12 sections or 250ms, never serializing workers per section!)
        if (mWorldEpoch.load(std::memory_order_acquire) == startEpoch) {
            std::lock_guard<std::mutex> wlk(mGenWriteMutex);
            mPendingGenDbWrites.push_back(std::move(sec));
            FlushPendingGenWritesLocked(false);
        }

        if (lowVramNow && ((++genCounter & 7u) == 0u)) {
            ::Sleep(1u); // Preserve RTX 3050 4GB laptop CPU/thermal headroom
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
