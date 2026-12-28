#include "lod/LodManager.h"
#include "bedrock/BedrockOffsets.h"
#include "core/LogDir.h"
#include "core/Logger.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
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

struct SectionPriority {
    uint8_t wave  = 3u;
    float   score = 0.0f;
};

// 4-tier strict priority ranking shared across mLoadQueue, mHostGenQueue, AND mReadyUploads:
//   Tier 0: Immediate near-edge DL0 (<= nativeBlocks + 192m, ~35-50 tiles sealing the 8ch seam immediately)
//   Tier 1: Coarse DL4..DL5 skyline shell (~25-55 fast 64-sample tiles -> <0.5s 360-degree horizon & parent fallback!)
//   Tier 2: Outer DL0 + DL1 (frustum-weighted)
//   Tier 3: DL2..DL3 mid-range fill (frustum-weighted)
inline SectionPriority ComputeSectionWaveAndScore(
    const SectionKey& key,
    float camX, float camZ,
    float fwdX, float fwdZ,
    float nativeBlocks
) noexcept {
    const float secBlocks = static_cast<float>(kSectionGridDim << key.detailLevel);
    const float cxW       = (static_cast<float>(key.secX) + 0.5f) * secBlocks;
    const float czW       = (static_cast<float>(key.secZ) + 0.5f) * secBlocks;
    const float rawDist   = std::hypot(cxW - camX, czW - camZ);
    const float viewDist  = ComputeViewWeightedDist(cxW, czW, camX, camZ, fwdX, fwdZ);
    if (key.detailLevel == 0u && rawDist <= nativeBlocks + 192.0f) {
        return SectionPriority{ 0u, viewDist };
    }
    if (key.detailLevel >= 4u) {
        return SectionPriority{ 1u, viewDist };
    }
    if (key.detailLevel <= 1u) {
        return SectionPriority{ 2u, viewDist + static_cast<float>(key.detailLevel) * 128.0f };
    }
    return SectionPriority{ 3u, viewDist + static_cast<float>(key.detailLevel) * 64.0f };
}

inline bool PriorityLess(const SectionPriority& a, const SectionPriority& b) noexcept {
    return (a.wave != b.wave) ? (a.wave < b.wave) : (a.score < b.score);
}

static_assert(sizeof(BedrockLodLiveSpanV1) == 12u, "BedrockLodLiveSpanV1 must be exactly 12 bytes");
static_assert(sizeof(BedrockLodLiveChunkV1) == 540u + BEDROCK_LOD_LIVE_MAX_SPANS * 12u, "BedrockLodLiveChunkV1 size mismatch");

std::string SanitizeRemoteLevelName(const char* rawName) {
    if (rawName == nullptr || rawName[0] == '\0') return {};
    std::string out;
    out.reserve(48u);
    for (size_t i = 0u; rawName[i] != '\0' && out.size() < 48u; ++i) {
        const unsigned char c = static_cast<unsigned char>(rawName[i]);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ' || c == '_' || c == '-') {
            if (!out.empty() && out.back() != '_') out.push_back('_');
        }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out;
}

inline uint32_t CountEmptyColumns(const LodSection& sec) noexcept {
    uint32_t empty = 0u;
    for (uint32_t i = 0u; i < kSectionColumns; ++i) {
        if (sec.colOffsets[i] == sec.colOffsets[i + 1u]) ++empty;
    }
    return empty;
}

// Per-column hybrid merge: Real LevelDB/live columns ALWAYS win; empty/unexplored columns
// seamlessly inherit matching HostWorldGen spans so explored edges never form rectangular cliffs.
void MergeRealAndGenSections(
    const LodSection& realSec,
    const LodSection& genSec,
    LodSection&       outMerged
) noexcept {
    outMerged = {};
    outMerged.key = realSec.key;
    outMerged.spans.reserve(realSec.spans.size() + genSec.spans.size());
    for (uint32_t col = 0u; col < kSectionColumns; ++col) {
        outMerged.colOffsets[col] = static_cast<uint32_t>(outMerged.spans.size());
        const uint32_t rb = realSec.colOffsets[col];
        const uint32_t re = realSec.colOffsets[col + 1u];
        if (rb < re) {
            outMerged.spans.insert(outMerged.spans.end(), realSec.spans.begin() + rb, realSec.spans.begin() + re);
            outMerged.maxHeightMap[col] = realSec.maxHeightMap[col];
        } else {
            const uint32_t gb = genSec.colOffsets[col];
            const uint32_t ge = genSec.colOffsets[col + 1u];
            if (gb < ge) {
                outMerged.spans.insert(outMerged.spans.end(), genSec.spans.begin() + gb, genSec.spans.begin() + ge);
                outMerged.maxHeightMap[col] = genSec.maxHeightMap[col];
            } else {
                outMerged.maxHeightMap[col] = 0u;
            }
        }
    }
    outMerged.colOffsets[kSectionColumns] = static_cast<uint32_t>(outMerged.spans.size());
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
    // Calibrated to textured leaf albedo (colormap * ~0.58..0.64 grayscale leaf texture) to match native VibrantPT 1:1!
    switch (treeKind) {
    case BEDROCK_TREE_PLAINS_SPARSE:     return { 0.018f,  5u,  7u, 2u, 2u,  68u, 106u,  34u,  80u, 118u,  42u, 15u }; // Plains / Meadow
    case BEDROCK_TREE_FOREST_OAK:        return { 0.340f,  5u,  7u, 3u, 2u,  58u, 102u,  32u,  84u, 114u,  54u, 22u }; // Forest (oak + birch)
    case BEDROCK_TREE_BIRCH:             return { 0.300f,  5u,  8u, 3u, 2u,  84u, 112u,  56u,  96u, 122u,  64u, 20u }; // Birch Forest
    case BEDROCK_TREE_DARK_FOREST:       return { 0.680f,  6u,  9u, 4u, 3u,  44u,  78u,  28u,  54u,  90u,  34u, 25u }; // Dark Forest
    case BEDROCK_TREE_TAIGA_SPRUCE:      return { 0.400f,  7u, 12u, 4u, 2u,  52u,  86u,  54u,  62u,  96u,  64u, 20u }; // Taiga (muted pine spire)
    case BEDROCK_TREE_JUNGLE_EMERGENT:   return { 0.640f, 10u, 20u, 5u, 3u,  38u, 114u,  22u,  52u, 128u,  30u, 25u }; // Jungle (tall emergent)
    case BEDROCK_TREE_SAVANNA_ACACIA:    return { 0.120f,  5u,  7u, 2u, 4u, 104u, 102u,  36u, 114u, 108u,  42u, 20u }; // Savanna (wide flat umbrella)
    case BEDROCK_TREE_CHERRY_GROVE:      return { 0.280f,  5u,  8u, 3u, 3u, 244u, 167u, 193u, 250u, 194u, 212u, 35u }; // Cherry Grove (#F4A7C1 pink!)
    case BEDROCK_TREE_SWAMP_MANGROVE:    return { 0.360f,  5u,  8u, 4u, 3u,  62u,  76u,  36u,  54u,  68u,  32u, 25u }; // Swamp / Mangrove (weeping crown)
    case BEDROCK_TREE_PALE_GARDEN:       return { 0.620f,  6u,  9u, 4u, 3u, 108u, 114u,  98u,  96u, 102u,  90u, 30u }; // Pale Garden
    case BEDROCK_TREE_SNOWY_TAIGA:       return { 0.380f,  7u, 12u, 4u, 2u,  54u,  88u,  60u, 216u, 228u, 238u, 35u }; // Snowy Taiga (frost spire)
    case BEDROCK_TREE_OLD_GROWTH_SPRUCE: return { 0.480f, 11u, 18u, 5u, 2u,  46u,  78u,  50u,  58u,  90u,  60u, 22u }; // Old Growth Spruce (tall spire)
    case BEDROCK_TREE_FLOWER_FOREST:     return { 0.280f,  5u,  8u, 3u, 2u,  62u, 108u,  36u,  90u, 118u,  58u, 30u }; // Flower Forest
    case BEDROCK_TREE_CRIMSON_FUNGI:     return { 0.260f,  6u, 10u, 3u, 3u, 142u,  28u,  34u, 244u, 162u,  66u, 18u }; // Nether Crimson Fungi + Shroomlight
    case BEDROCK_TREE_WARPED_FUNGI:      return { 0.260f,  6u, 10u, 3u, 3u,  24u, 138u, 130u, 244u, 168u,  70u, 18u }; // Nether Warped Fungi + Shroomlight
    case BEDROCK_TREE_BASALT_PILLARS:    return { 0.220f,  5u, 12u, 5u, 1u,  72u,  74u,  80u,  58u,  60u,  66u, 30u }; // Nether Basalt Spires
    case BEDROCK_TREE_END_CHORUS:        return { 0.140f,  5u, 11u, 4u, 1u, 143u, 107u, 168u, 226u, 212u, 236u, 24u }; // End Outer-Island Chorus (#8F6BA8)
    default:                             return { 0.0f,    0u,  0u, 0u, 0u,   0u,   0u,   0u,   0u,   0u,   0u,  0u };
    }
}

struct SynthCanopyHit {
    bool    active      = false;
    bool    isEmissive  = false;
    bool    isFoliage   = true;
    bool    hasTrunk    = false;
    int32_t topY        = 0;
    uint8_t thick       = 2u;
    uint8_t blockLight4 = 0u;
    uint8_t r = 0u, g = 0u, b = 0u;
    uint8_t trunkR = 109u, trunkG = 85u, trunkB = 51u;
};

constexpr void GetTreeBarkRgb(uint8_t treeKind, uint8_t& r, uint8_t& g, uint8_t& b) noexcept {
    switch (treeKind) {
    case BEDROCK_TREE_BIRCH:             r = 216u; g = 213u; b = 206u; break;
    case BEDROCK_TREE_TAIGA_SPRUCE:
    case BEDROCK_TREE_SNOWY_TAIGA:
    case BEDROCK_TREE_OLD_GROWTH_SPRUCE: r =  58u; g =  37u; b =  16u; break;
    case BEDROCK_TREE_DARK_FOREST:       r =  60u; g =  46u; b =  26u; break;
    case BEDROCK_TREE_JUNGLE_EMERGENT:   r =  86u; g =  68u; b =  28u; break;
    case BEDROCK_TREE_SAVANNA_ACACIA:    r = 103u; g =  96u; b =  86u; break;
    case BEDROCK_TREE_CHERRY_GROVE:      r =  62u; g =  42u; b =  48u; break;
    case BEDROCK_TREE_SWAMP_MANGROVE:    r =  83u; g =  66u; b =  46u; break;
    case BEDROCK_TREE_PALE_GARDEN:       r = 104u; g =  98u; b =  92u; break;
    case BEDROCK_TREE_CRIMSON_FUNGI:     r = 102u; g =  48u; b =  72u; break;
    case BEDROCK_TREE_WARPED_FUNGI:      r =  44u; g = 108u; b = 104u; break;
    default:                             r = 109u; g =  85u; b =  51u; break; // Oak
    }
}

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

    // Cluster-uniform quantized RGB (multiples of 8) so LodMesher's 2D greedy merger collapses tree crowns cleanly!
    auto applyClusterTint = [](uint8_t baseC, uint64_t h, uint32_t shift) noexcept -> uint8_t {
        const int delta  = static_cast<int>((h >> shift) & 15u) - 8; // +-4% per tree cluster
        const int scaled = static_cast<int>(baseC) + (static_cast<int>(baseC) * delta) / 200;
        const int clamped = std::clamp(scaled, 16, 248);
        return static_cast<uint8_t>(clamped & ~7);
    };

    if (detailLevel <= 1u) {
        // DL0 (1 blk/col) & DL1 (2 blk/col): 3x3 neighborhood of deterministic tree cells with 2-block-tiered crowns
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

                int32_t tx = cx * cellSpan + static_cast<int32_t>((h >> 16u) % static_cast<uint64_t>(cellSpan));
                int32_t tz = cz * cellSpan + static_cast<int32_t>((h >> 24u) % static_cast<uint64_t>(cellSpan));
                // On DL1 (step=2), align trunk center to even world coordinates so trunks are ALWAYS sampled cleanly!
                if (detailLevel == 1u) {
                    tx &= ~1;
                    tz &= ~1;
                }
                const int32_t ox = wx - tx;
                const int32_t oz = wz - tz;
                const int32_t r  = static_cast<int32_t>(prof.radiusBlocks) + ((detailLevel == 1u) ? 1 : 0);
                const int32_t d2 = ox * ox + oz * oz;
                if (d2 > r * r) continue;

                const uint32_t spanH = std::max<uint32_t>(1u, static_cast<uint32_t>(prof.maxH - prof.minH + 1u));
                const int32_t  treeH = static_cast<int32_t>(prof.minH) + static_cast<int32_t>((h >> 32u) % spanH);
                int32_t domeDrop = d2 / 3;
                if (treeKind == BEDROCK_TREE_TAIGA_SPRUCE || treeKind == BEDROCK_TREE_SNOWY_TAIGA ||
                    treeKind == BEDROCK_TREE_OLD_GROWTH_SPRUCE) {
                    domeDrop = (d2 * 3 + 1) / 2; // Sharp pointed conical spruce spire
                } else if (treeKind == BEDROCK_TREE_SAVANNA_ACACIA) {
                    domeDrop = (d2 >= 12) ? 1 : 0; // Wide flat umbrella acacia crown
                } else if (treeKind == BEDROCK_TREE_BASALT_PILLARS || treeKind == BEDROCK_TREE_END_CHORUS) {
                    domeDrop = d2; // Vertical basalt pillar / chorus stalk
                }
                // Quantize canopy top to clean 2-block tiers so neighboring columns merge into large greedy rectangles
                const int32_t  rawTop   = groundY + std::max(2, treeH - domeDrop);
                const int32_t  candTop  = (rawTop + 1) & ~1;
                if (!out.active || candTop > out.topY) {
                    const bool isShroom = (treeKind == BEDROCK_TREE_CRIMSON_FUNGI || treeKind == BEDROCK_TREE_WARPED_FUNGI);
                    const bool isPillar = (treeKind == BEDROCK_TREE_BASALT_PILLARS || treeKind == BEDROCK_TREE_END_CHORUS);
                    const bool isGlowCap = isShroom && (((h >> 40u) % 100u) < prof.altProbPct) && (d2 <= 2);
                    const bool useAlt = isGlowCap ||
                                        (!isShroom && (((h >> 40u) % 100u) < prof.altProbPct)) ||
                                        (treeKind == BEDROCK_TREE_SNOWY_TAIGA && d2 <= 1) ||
                                        (treeKind == BEDROCK_TREE_END_CHORUS && d2 == 0 && ((h >> 42u) & 3u) == 0u);
                    const uint8_t br = useAlt ? prof.altR : prof.r;
                    const uint8_t bg = useAlt ? prof.altG : prof.g;
                    const uint8_t bb = useAlt ? prof.altB : prof.b;
                    // Ground canopy underside cleanly (never leave huge hollow floating cube gaps above ground!)
                    const int32_t maxGapUnder = (treeKind == BEDROCK_TREE_JUNGLE_EMERGENT || treeKind == BEDROCK_TREE_OLD_GROWTH_SPRUCE) ? 5
                                              : ((treeKind == BEDROCK_TREE_SAVANNA_ACACIA || treeKind == BEDROCK_TREE_DARK_FOREST) ? 4 : 3);
                    const int32_t minThickForAttach = std::max(1, (candTop - groundY) - maxGapUnder);
                    const int32_t baseThick = isPillar
                        ? std::clamp(candTop - groundY, 2, 12)
                        : std::max<int32_t>(static_cast<int32_t>(prof.thick), minThickForAttach);
                    const bool thickTrunkSpecies = (treeKind == BEDROCK_TREE_DARK_FOREST || treeKind == BEDROCK_TREE_JUNGLE_EMERGENT || treeKind == BEDROCK_TREE_OLD_GROWTH_SPRUCE);
                    const int32_t trunkRadiusSq  = (detailLevel == 0u && thickTrunkSpecies) ? 1 : 0;
                    out.active      = true;
                    out.topY        = candTop;
                    out.thick       = static_cast<uint8_t>(std::clamp(baseThick, 1, 24));
                    out.isFoliage   = !isPillar;
                    out.isEmissive  = isGlowCap;
                    out.blockLight4 = isGlowCap ? 14u : (isShroom ? 6u : 0u);
                    out.hasTrunk    = !isPillar && (d2 <= trunkRadiusSq);
                    GetTreeBarkRgb(treeKind, out.trunkR, out.trunkG, out.trunkB);
                    out.r           = applyClusterTint(br, h, 48u);
                    out.g           = applyClusterTint(bg, h, 52u);
                    out.b           = applyClusterTint(bb, h, 56u);
                }
            }
        }
        return out;
    }

    // DL2 (4 blk/col) & DL3 (8 blk/col): cluster-grouped macro canopy blocks (2x2 cell clusters for high greedy merge!)
    const int32_t step = 1 << (detailLevel + 1u);
    const int32_t cx   = FloorDivN(wx, step);
    const int32_t cz   = FloorDivN(wz, step);
    const uint64_t h   = HashCell2D(worldSeed ^ 0x517CC1B727220A95ull, cx, cz);
    const float macroProb = std::min(0.92f, prof.cellProb * 1.25f);
    if ((h & 0xFFFFu) < static_cast<uint32_t>(macroProb * 65535.0f)) {
        const uint32_t spanH = std::max<uint32_t>(1u, static_cast<uint32_t>(prof.maxH - prof.minH + 1u));
        const int32_t  treeH = static_cast<int32_t>(prof.minH) + static_cast<int32_t>((h >> 24u) % spanH);
        const bool isShroom = (treeKind == BEDROCK_TREE_CRIMSON_FUNGI || treeKind == BEDROCK_TREE_WARPED_FUNGI);
        const bool useAlt   = (((h >> 36u) % 100u) < prof.altProbPct);
        const uint8_t br = useAlt ? prof.altR : prof.r;
        const uint8_t bg = useAlt ? prof.altG : prof.g;
        const uint8_t bb = useAlt ? prof.altB : prof.b;
        out.active      = true;
        out.topY        = ((groundY + std::max(3, treeH - 1)) + 1) & ~1;
        out.thick       = static_cast<uint8_t>(std::min<int32_t>(6, std::max<int32_t>(3, treeH - 2)));
        out.isFoliage   = (treeKind != BEDROCK_TREE_BASALT_PILLARS && treeKind != BEDROCK_TREE_END_CHORUS);
        out.isEmissive  = isShroom && useAlt;
        out.blockLight4 = (isShroom && useAlt) ? 13u : 0u;
        out.r           = applyClusterTint(br, h, 44u);
        out.g           = applyClusterTint(bg, h, 48u);
        out.b           = applyClusterTint(bb, h, 52u);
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

const BedrockHostApiV2* QueryHostApiV2() noexcept {
    static std::atomic<const BedrockHostApiV2*> sCached{ nullptr };
    static std::atomic<bool>                    sResolved{ false };
    if (const auto* p = sCached.load(std::memory_order_acquire)) return p;
    if (HMODULE hHost = ::GetModuleHandleW(L"BedrockInjector.dll")) {
        if (auto fn = reinterpret_cast<PFN_BedrockInjector_QueryHostApiV2>(::GetProcAddress(hHost, "BedrockInjector_QueryHostApiV2"))) {
            if (const BedrockHostApiV2* api = fn(BEDROCK_HOST_API_ABI_V2)) {
                sCached.store(api, std::memory_order_release);
                core::SetHostVisualProvider(api);
                if (!sResolved.exchange(true, std::memory_order_acq_rel)) {
                    core::LogInfo("[LodManager] Connected to priority-5 BedrockInjector.dll (BedrockHostApiV2: All-Dim 3D + Pack Registry)");
                }
                return api;
            }
        }
    }
    return nullptr;
}

inline bool HasSamplerForDimension(uint32_t mask, int32_t dimId) noexcept {
    if (dimId == 0) return (mask & (BEDROCK_HOST_SAMPLER_OVERWORLD | BEDROCK_HOST_SAMPLER_FLAT)) != 0u;
    if (dimId == 1) return (mask & BEDROCK_HOST_SAMPLER_NETHER) != 0u;
    if (dimId == 2) return (mask & BEDROCK_HOST_SAMPLER_END) != 0u;
    return false;
}

// Upsamples a coarse multi-span BedrockHostColumnV2 grid (8x8 or 16x16) to 64x64 section columns.
void ExpandCoarseColumnsV2To64x64(
    const BedrockHostColumnV2* coarse,
    uint32_t                   coarseDim,
    int32_t                    dimId,
    BedrockHostColumnV2        out64[kSectionColumns]
) noexcept {
    if (coarseDim == kSectionGridDim) {
        std::memcpy(out64, coarse, sizeof(BedrockHostColumnV2) * kSectionColumns);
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

            BedrockHostColumnV2 dst = coarse[zn * coarseDim + xn];
            // Smooth Overworld topmost solid surface height bilinearly (including multi-span cliffs/overhangs!)
            // while keeping Nether/End multi-span caverns crisp
            if (dimId == 0 && dst.spanCount >= 1u) {
                const uint32_t topIdx = std::min<uint32_t>(dst.spanCount, BEDROCK_HOST_MAX_SPANS) - 1u;
                if ((dst.spans[topIdx].flags & (BEDROCK_SPAN_FLAG_WATER | BEDROCK_SPAN_FLAG_LAVA)) == 0u) {
                    const auto& c00 = coarse[z0 * coarseDim + x0];
                    const auto& c10 = coarse[z0 * coarseDim + x1];
                    const auto& c01 = coarse[z1 * coarseDim + x0];
                    const auto& c11 = coarse[z1 * coarseDim + x1];
                    auto topYOf = [&](const BedrockHostColumnV2& c) noexcept -> float {
                        return (c.spanCount > 0u) ? static_cast<float>(c.spans[std::min<uint32_t>(c.spanCount, BEDROCK_HOST_MAX_SPANS) - 1u].yTop)
                                                  : static_cast<float>(dst.spans[topIdx].yTop);
                    };
                    const float y0 = topYOf(c00) + (topYOf(c10) - topYOf(c00)) * tx;
                    const float y1 = topYOf(c01) + (topYOf(c11) - topYOf(c01)) * tx;
                    const int16_t iy = static_cast<int16_t>(std::clamp<int32_t>(static_cast<int32_t>(std::lround(y0 + (y1 - y0) * tz)), kWorldMinY, 319));
                    dst.spans[topIdx].yTop = std::max(dst.spans[topIdx].yBottom, iy);
                }
            }
            out64[z * kSectionGridDim + x] = dst;
        }
    }
}

// Resolves 100% active resource-pack & biome foliage RGB via BedrockHostApiV2 so Autumn Forest / custom pack
// leaves & biome canopies match native chunks 1:1 (multiplies grayscale leaf texture luminance by species/biome tint!).
void ResolvePackTreeCanopyRgb(
    const BedrockHostApiV2* hostApiV2,
    uint16_t                biomeId,
    uint8_t                 treeKind,
    uint8_t&                ioR,
    uint8_t&                ioG,
    uint8_t&                ioB
) noexcept {
    if (hostApiV2 == nullptr) return;
    if (treeKind == BEDROCK_TREE_CHERRY_GROVE || treeKind == BEDROCK_TREE_PALE_GARDEN ||
        treeKind == BEDROCK_TREE_CRIMSON_FUNGI || treeKind == BEDROCK_TREE_WARPED_FUNGI ||
        treeKind == BEDROCK_TREE_BASALT_PILLARS || treeKind == BEDROCK_TREE_END_CHORUS) {
        return;
    }
    // Preserve snowy spruce white frost caps untouched
    if (treeKind == BEDROCK_TREE_SNOWY_TAIGA && ioR > 180u && ioG > 180u && ioB > 180u) {
        return;
    }
    const bool isSpruce = (treeKind == BEDROCK_TREE_TAIGA_SPRUCE || treeKind == BEDROCK_TREE_SNOWY_TAIGA || treeKind == BEDROCK_TREE_OLD_GROWTH_SPRUCE);
    const bool isBirch  = (treeKind == BEDROCK_TREE_BIRCH);
    const bool isDark   = (treeKind == BEDROCK_TREE_DARK_FOREST);
    const char* leafBlock = "oak_leaves";
    if (isBirch) leafBlock = "birch_leaves";
    else if (isSpruce) leafBlock = "spruce_leaves";
    else if (isDark) leafBlock = "dark_oak_leaves";
    else if (treeKind == BEDROCK_TREE_JUNGLE_EMERGENT) leafBlock = "jungle_leaves";
    else if (treeKind == BEDROCK_TREE_SAVANNA_ACACIA) leafBlock = "acacia_leaves";
    else if (treeKind == BEDROCK_TREE_SWAMP_MANGROVE) leafBlock = "mangrove_leaves";

    // Preserve per-tree cluster shade factor (~0.92..1.08) so canopies keep subtle depth variation
    const float varScale = std::clamp((static_cast<float>(ioR) + static_cast<float>(ioG) + static_cast<float>(ioB)) / 200.0f, 0.88f, 1.12f);

    float texLuma = isSpruce ? 0.56f : (isBirch ? 0.66f : (isDark ? 0.54f : 0.62f));
    if (hostApiV2->QueryBlockVisualByName != nullptr) {
        BedrockHostBlockVisualV2 hv{};
        if (hostApiV2->QueryBlockVisualByName(leafBlock, &hv) != 0 && hv.valid != 0u && hv.topRgb24 != 0u) {
            const uint8_t pr = static_cast<uint8_t>((hv.topRgb24 >> 16u) & 0xFFu);
            const uint8_t pg = static_cast<uint8_t>((hv.topRgb24 >> 8u)  & 0xFFu);
            const uint8_t pb = static_cast<uint8_t>( hv.topRgb24         & 0xFFu);
            if (hv.tintMode == 0u) {
                // Active resource pack provides pre-colored leaves (e.g. Autumn Forest crimson/amber/gold)!
                ioR = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(pr * varScale), 16, 248) & ~7);
                ioG = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(pg * varScale), 16, 248) & ~7);
                ioB = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(pb * varScale), 16, 248) & ~7);
                return;
            }
            const float avgGray = (static_cast<float>(pr) + static_cast<float>(pg) + static_cast<float>(pb)) * (1.0f / (3.0f * 255.0f));
            texLuma = std::clamp(avgGray, 0.42f, 0.78f);
        }
    }
    // Spruce & birch use Minecraft's fixed species colormaps (never generic bright biome foliageRgb24!)
    if (isSpruce) {
        const float mul = texLuma * varScale;
        ioR = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(97.0f * mul),  16, 248) & ~7);
        ioG = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(153.0f * mul), 16, 248) & ~7);
        ioB = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(97.0f * mul),  16, 248) & ~7);
        return;
    }
    if (isBirch) {
        const float mul = texLuma * varScale;
        ioR = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(128.0f * mul), 16, 248) & ~7);
        ioG = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(167.0f * mul), 16, 248) & ~7);
        ioB = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(85.0f * mul),  16, 248) & ~7);
        return;
    }
    if (hostApiV2->QueryBiomeVisualById != nullptr) {
        BedrockHostBiomeVisualV2 bv{};
        if (hostApiV2->QueryBiomeVisualById(biomeId, &bv) != 0 && bv.foliageRgb24 != 0u) {
            const float fr = static_cast<float>((bv.foliageRgb24 >> 16u) & 0xFFu);
            const float fg = static_cast<float>((bv.foliageRgb24 >> 8u)  & 0xFFu);
            const float fb = static_cast<float>( bv.foliageRgb24         & 0xFFu);
            const float mul = texLuma * varScale * (isDark ? 0.82f : 1.0f);
            ioR = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(fr * mul), 16, 248) & ~7);
            ioG = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(fg * mul), 16, 248) & ~7);
            ioB = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(fb * mul), 16, 248) & ~7);
        }
    }
}

void BuildSectionFromHostColumnsV2(
    const BedrockHostApiV2*    hostApiV2,
    int32_t                    dimId,
    const SectionKey&          key,
    const BedrockHostColumnV2* cols,
    uint64_t                   worldSeed,
    bool                       enableGeneratedTrees,
    bool                       enableDimensionFlora,
    LodSection&                outSec
) noexcept {
    outSec = {};
    outSec.key = key;
    outSec.spans.reserve(kSectionColumns * 3u);

    const int32_t step    = 1 << key.detailLevel;
    const int32_t originX = key.secX * static_cast<int32_t>(kSectionGridDim << key.detailLevel);
    const int32_t originZ = key.secZ * static_cast<int32_t>(kSectionGridDim << key.detailLevel);

    // Push spans TOP-DOWN (matching ColumnBuilder.cpp) so spans[0] is always the topmost surface.
    for (uint32_t z = 0u; z < kSectionGridDim; ++z) {
        for (uint32_t x = 0u; x < kSectionGridDim; ++x) {
            const uint32_t idx = z * kSectionGridDim + x;
            outSec.colOffsets[idx] = static_cast<uint32_t>(outSec.spans.size());
            const BedrockHostColumnV2& c = cols[idx];
            if (c.spanCount == 0u) {
                outSec.maxHeightMap[idx] = 0u;
                continue;
            }

            int32_t highestY = kWorldMinY;
            const uint32_t nSpans = std::min<uint32_t>(c.spanCount, BEDROCK_HOST_MAX_SPANS);
            const BedrockHostSpanV2& topSp = c.spans[nSpans - 1u];

            // Deterministic Overworld species trees + Nether/End dimension flora (live-toggleable in F9!)
            bool foldedCoarseCanopy = false;
            const bool allowOwTree  = (dimId == 0 && enableGeneratedTrees && c.treeKind != 0u && key.detailLevel <= 3u &&
                                       (topSp.flags & (BEDROCK_SPAN_FLAG_WATER | BEDROCK_SPAN_FLAG_LAVA)) == 0u);
            const bool allowEndFl   = (dimId == 2 && enableDimensionFlora && c.treeKind == BEDROCK_TREE_END_CHORUS && key.detailLevel <= 2u);
            if (allowOwTree || allowEndFl) {
                const int32_t surfY = std::clamp<int32_t>(topSp.yTop, kWorldMinY, 319);
                const int32_t wx = originX + static_cast<int32_t>(x) * step;
                const int32_t wz = originZ + static_cast<int32_t>(z) * step;
                SynthCanopyHit tree = EvaluateDeterministicCanopy(worldSeed, key.detailLevel, wx, wz, surfY, c.treeKind);
                if (tree.active && tree.topY > surfY + 1) {
                    // Use 100% active resource-pack leaf texture or biome colormap RGB (eliminates vanilla-green canopy mismatch!)
                    if (dimId == 0) {
                        ResolvePackTreeCanopyRgb(hostApiV2, c.biomeId, c.treeKind, tree.r, tree.g, tree.b);
                    }
                    const int32_t clampedTop = std::min(tree.topY, 319);
                    const uint8_t cFlags = static_cast<uint8_t>(kSpanFlagSolid |
                        (tree.isFoliage ? kSpanFlagFoliage : 0u) |
                        (tree.isEmissive ? kSpanFlagEmissive : 0u));
                    if (dimId == 0 && key.detailLevel >= 2u && nSpans == 1u) {
                        const int32_t mergedH  = std::clamp(clampedTop - kWorldMinY + 1, 1, 1024);
                        outSec.spans.push_back(ColumnSpan::Make(
                            clampedTop, static_cast<uint32_t>(mergedH), 15u, tree.blockLight4, cFlags,
                            tree.r, tree.g, tree.b, 0u
                        ));
                        foldedCoarseCanopy = true;
                    } else {
                        const uint32_t canopyH = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(tree.thick), 1, clampedTop - surfY));
                        outSec.spans.push_back(ColumnSpan::Make(
                            clampedTop, canopyH, 15u, tree.blockLight4, cFlags,
                            tree.r, tree.g, tree.b, 0u
                        ));
                        // Solid grounded bark trunk extending smoothly from surfY up to canopyTop - 1 (zero floating gap!)
                        if (tree.hasTrunk && clampedTop > surfY + 1) {
                            const int32_t trunkTop = std::max(surfY + 1, clampedTop - 1);
                            const uint32_t trunkH  = static_cast<uint32_t>(std::max(1, trunkTop - surfY + 1));
                            outSec.spans.push_back(ColumnSpan::Make(
                                trunkTop, trunkH, 10u, 0u, static_cast<uint8_t>(kSpanFlagSolid),
                                tree.trunkR, tree.trunkG, tree.trunkB, 0u
                            ));
                        }
                    }
                    highestY = std::max(highestY, clampedTop);
                }
            }

            if (!foldedCoarseCanopy) {
                // Emit host spans TOP-DOWN (c.spans is bottom-to-top)
                // For Nether dimension flora (Crimson/Warped giant fungi + shroomlight, Basalt pillars),
                // check cavern headroom between floor and ceiling before sprouting!
                int32_t netherCeilBot = 128;
                int32_t netherFloorTop = -1;
                if (dimId == 1 && enableDimensionFlora && c.treeKind >= BEDROCK_TREE_CRIMSON_FUNGI &&
                    c.treeKind <= BEDROCK_TREE_BASALT_PILLARS && key.detailLevel <= 2u) {
                    for (uint32_t ni = 0u; ni < nSpans; ++ni) {
                        if ((c.spans[ni].flags & BEDROCK_SPAN_FLAG_CEILING) != 0u) {
                            netherCeilBot = std::min<int32_t>(netherCeilBot, c.spans[ni].yBottom);
                        } else if ((c.spans[ni].flags & BEDROCK_SPAN_FLAG_LAVA) == 0u && c.spans[ni].yTop >= 32) {
                            netherFloorTop = std::max<int32_t>(netherFloorTop, c.spans[ni].yTop);
                        }
                    }
                }
                bool emittedNetherFlora = false;

                for (uint32_t si = nSpans; si > 0u; --si) {
                    const BedrockHostSpanV2& sp = c.spans[si - 1u];
                    const int32_t yTop = std::clamp<int32_t>(sp.yTop, kWorldMinY, 384);
                    const int32_t yBot = std::clamp<int32_t>(sp.yBottom, kWorldMinY, yTop);
                    const uint32_t h   = static_cast<uint32_t>(std::max(1, yTop - yBot + 1));

                    if (!emittedNetherFlora && dimId == 1 && netherFloorTop >= 32 &&
                        (netherCeilBot - netherFloorTop) >= 9 && yTop == netherFloorTop &&
                        (sp.flags & (BEDROCK_SPAN_FLAG_CEILING | BEDROCK_SPAN_FLAG_LAVA)) == 0u) {
                        emittedNetherFlora = true;
                        const int32_t wx = originX + static_cast<int32_t>(x) * step;
                        const int32_t wz = originZ + static_cast<int32_t>(z) * step;
                        const SynthCanopyHit nf = EvaluateDeterministicCanopy(worldSeed, key.detailLevel, wx, wz, netherFloorTop, c.treeKind);
                        if (nf.active && nf.topY > netherFloorTop + 1 && nf.topY < netherCeilBot - 2) {
                            const uint8_t nfFlags = static_cast<uint8_t>(kSpanFlagSolid |
                                (nf.isFoliage ? kSpanFlagFoliage : 0u) |
                                (nf.isEmissive ? kSpanFlagEmissive : 0u));
                            const uint32_t nfH = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(nf.thick), 1, nf.topY - netherFloorTop));
                            outSec.spans.push_back(ColumnSpan::Make(
                                nf.topY, nfH, 2u, nf.blockLight4, nfFlags, nf.r, nf.g, nf.b, 0u
                            ));
                            const int32_t nfBot = nf.topY - static_cast<int32_t>(nfH) + 1;
                            if (nf.hasTrunk && nfBot > netherFloorTop + 1) {
                                const int32_t stemTop = nfBot - 1;
                                const uint32_t stemH  = static_cast<uint32_t>(std::max(1, stemTop - netherFloorTop));
                                outSec.spans.push_back(ColumnSpan::Make(
                                    stemTop, stemH, 2u, 0u, static_cast<uint8_t>(kSpanFlagSolid),
                                    nf.trunkR, nf.trunkG, nf.trunkB, 0u
                                ));
                            }
                            highestY = std::max(highestY, nf.topY);
                        }
                    }

                    uint8_t spanFlags = 0u;
                    if ((sp.flags & BEDROCK_SPAN_FLAG_SOLID) != 0u)    spanFlags |= kSpanFlagSolid;
                    if ((sp.flags & BEDROCK_SPAN_FLAG_WATER) != 0u)    spanFlags |= kSpanFlagWater;
                    if ((sp.flags & BEDROCK_SPAN_FLAG_FOLIAGE) != 0u)  spanFlags |= kSpanFlagFoliage;
                    if ((sp.flags & BEDROCK_SPAN_FLAG_EMISSIVE) != 0u) spanFlags |= kSpanFlagEmissive;

                    uint8_t meta = 0u;
                    if ((sp.flags & BEDROCK_SPAN_FLAG_COOL_LIGHT) != 0u) meta |= kSpanMetaCoolLight;
                    if ((sp.flags & BEDROCK_SPAN_FLAG_CEILING) != 0u)    meta |= kSpanMetaNetherCeiling;
                    if ((sp.flags & BEDROCK_SPAN_FLAG_WATER) != 0u) {
                        meta |= static_cast<uint8_t>(std::min<uint32_t>(h * 4u, 63u) & kSpanMetaPayloadMask);
                    } else if ((sp.flags & BEDROCK_SPAN_FLAG_GRASS_SIDE) != 0u) {
                        meta |= 2u;
                    }

                    const uint8_t skyL = (dimId == 1) ? 2u : ((si == nSpans) ? 15u : 6u);
                    const uint8_t r    = static_cast<uint8_t>((sp.topRgb24 >> 16u) & 0xFFu);
                    const uint8_t g    = static_cast<uint8_t>((sp.topRgb24 >> 8u)  & 0xFFu);
                    const uint8_t b    = static_cast<uint8_t>( sp.topRgb24         & 0xFFu);

                    // Overworld Grounded Foundation Invariant: anchor lowest solid span strictly to kWorldMinY (-64)!
                    const bool isOwFoundation = (dimId == 0 && si == 1u && (sp.flags & BEDROCK_SPAN_FLAG_WATER) == 0u);
                    const uint32_t effH = isOwFoundation
                        ? static_cast<uint32_t>(std::clamp(yTop - kWorldMinY + 1, 1, 1024))
                        : h;

                    // For Overworld DL0..DL1 dry grass surfaces with a distinct dirt/stone side color, split top 2-block cap
                    // + subsurface grounded cliff foundation down to -64 so cliff walls show true active-pack sideRgb24!
                    if (dimId == 0 && key.detailLevel <= 1u && si == nSpans &&
                        (sp.flags & BEDROCK_SPAN_FLAG_GRASS_SIDE) != 0u && effH > 2u && sp.sideRgb24 != sp.topRgb24) {
                        outSec.spans.push_back(ColumnSpan::Make(yTop, 2u, (highestY > yTop) ? 10u : skyL, sp.blockLight4, spanFlags, r, g, b, meta));
                        const uint8_t sr = static_cast<uint8_t>((sp.sideRgb24 >> 16u) & 0xFFu);
                        const uint8_t sg = static_cast<uint8_t>((sp.sideRgb24 >> 8u)  & 0xFFu);
                        const uint8_t sb = static_cast<uint8_t>( sp.sideRgb24         & 0xFFu);
                        const uint32_t subH = static_cast<uint32_t>(std::clamp((yTop - 2) - kWorldMinY + 1, 1, 1024));
                        outSec.spans.push_back(ColumnSpan::Make(yTop - 2, subH, 10u, 0u, static_cast<uint8_t>(kSpanFlagSolid), sr, sg, sb, 1u));
                    } else {
                        outSec.spans.push_back(ColumnSpan::Make(yTop, effH, skyL, sp.blockLight4, spanFlags, r, g, b, meta));
                    }
                    if ((sp.flags & BEDROCK_SPAN_FLAG_CEILING) == 0u) {
                        highestY = std::max(highestY, yTop);
                    }
                }
            }
            outSec.maxHeightMap[idx] = static_cast<uint16_t>(std::clamp(highestY - kWorldMinY, 0, 1023));
        }
    }
    outSec.colOffsets[kSectionColumns] = static_cast<uint32_t>(outSec.spans.size());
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
                if (interpY < dst.seaLevel) {
                    if ((dst.flags & BEDROCK_SAMPLE_FLAG_UNDERWATER) == 0u) {
                        // Never carry dry green grass rgb24 onto an interpolated shallow-water column!
                        dst.rgb24        = 0x2B5EA8u;
                        dst.surfaceClass = BEDROCK_SURFACE_WATER;
                    }
                    dst.flags |= BEDROCK_SAMPLE_FLAG_UNDERWATER;
                } else {
                    dst.flags &= ~BEDROCK_SAMPLE_FLAG_UNDERWATER;
                }
            }
            out64[z * kSectionGridDim + x] = dst;
        }
    }
}

void BuildSectionFromHostSamples(
    const SectionKey&                 key,
    const BedrockHostTerrainSampleV1* samples,
    uint64_t                          worldSeed,
    bool                              enableGeneratedTrees,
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
                const int32_t depth = std::clamp(seaY - surfY, 1, 127);
                const uint8_t wMeta = static_cast<uint8_t>(std::min<int32_t>(63, depth * 4) & kSpanMetaPayloadMask);
                outSec.spans.push_back(ColumnSpan::Make(
                    seaY, static_cast<uint32_t>(depth), 15u, 0u, static_cast<uint8_t>(kSpanFlagWater),
                    r, g, b, wMeta
                ));
                const uint32_t bedH = static_cast<uint32_t>(std::clamp(surfY - kWorldMinY + 1, 1, 1024));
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
                bool foldedCoarseCanopy  = false;
                const uint8_t treeKind = static_cast<uint8_t>((s.flags >> 4u) & 0x0Fu);
                // Overworld Grounded Foundation Invariant: always anchor primary terrain foundation to kWorldMinY (-64)!
                const int32_t skirtBot = kWorldMinY;

                if (enableGeneratedTrees && treeKind != 0u && (s.flags & BEDROCK_SAMPLE_FLAG_FLAT) == 0u && maxSlope <= (3 * step)) {
                    const int32_t wx = originX + static_cast<int32_t>(x) * step;
                    const int32_t wz = originZ + static_cast<int32_t>(z) * step;
                    SynthCanopyHit tree = EvaluateDeterministicCanopy(worldSeed, key.detailLevel, wx, wz, surfY, treeKind);
                    if (tree.active && tree.topY > surfY + 1) {
                        ResolvePackTreeCanopyRgb(QueryHostApiV2(), s.biomeId, treeKind, tree.r, tree.g, tree.b);
                        const int32_t clampedTop = std::min(tree.topY, 384);
                        if (key.detailLevel >= 2u) {
                            // On DL2..DL3, fold canopy into a single solid foliage cap anchored to -64
                            const int32_t mergedH = std::clamp(clampedTop - skirtBot + 1, 1, 1024);
                            outSec.spans.push_back(ColumnSpan::Make(
                                clampedTop, static_cast<uint32_t>(mergedH), 15u, 0u,
                                static_cast<uint8_t>(kSpanFlagSolid | kSpanFlagFoliage),
                                tree.r, tree.g, tree.b, 0u
                            ));
                            foldedCoarseCanopy = true;
                        } else {
                            const uint32_t canopyH = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(tree.thick), 1, clampedTop - surfY));
                            outSec.spans.push_back(ColumnSpan::Make(
                                clampedTop, canopyH, 15u, 0u,
                                static_cast<uint8_t>(kSpanFlagSolid | kSpanFlagFoliage),
                                tree.r, tree.g, tree.b, 0u
                            ));
                            if (tree.hasTrunk && clampedTop > surfY + 1) {
                                const int32_t trunkTop = std::max(surfY + 1, clampedTop - 1);
                                const uint32_t trunkH  = static_cast<uint32_t>(std::max(1, trunkTop - surfY + 1));
                                outSec.spans.push_back(ColumnSpan::Make(
                                    trunkTop, trunkH, 10u, 0u, static_cast<uint8_t>(kSpanFlagSolid),
                                    tree.trunkR, tree.trunkG, tree.trunkB, 0u
                                ));
                            }
                        }
                        topYForHeightmap = clampedTop;
                    }
                }

                if (!foldedCoarseCanopy) {
                    // Dry surface cap, then subsurface solid cliff skirt underneath
                    const int32_t totalH = std::max(1, surfY - skirtBot + 1);
                    const uint8_t groundSky = (topYForHeightmap > surfY) ? 10u : 15u;
                    if (key.detailLevel >= 2u) {
                        // Single consolidated solid column on coarse rings (cuts subsurface secondary span quads!)
                        outSec.spans.push_back(ColumnSpan::Make(
                            surfY, static_cast<uint32_t>(totalH), groundSky, 0u, static_cast<uint8_t>(kSpanFlagSolid),
                            r, g, b, (s.surfaceClass == BEDROCK_SURFACE_GRASS) ? 2u : 0u
                        ));
                    } else {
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
                    }
                }
                outSec.maxHeightMap[col] = static_cast<uint16_t>(std::clamp(topYForHeightmap - kWorldMinY, 0, 1023));
            }
        }
    }
    outSec.colOffsets[kSectionColumns] = static_cast<uint32_t>(outSec.spans.size());
}

// Pure shared HostWorldGen section generator used by both HostGenLoop and WorkerLoop partial-section hybrid merge.
// Prefers BedrockHostApiV2 (exact multi-dimension 3D density + active resource-pack colors), with V1 fallback.
bool GenerateHostSectionForKey(
    const BedrockHostApiV1*                  hostApi,
    int32_t                                  dimId,
    const SectionKey&                        key,
    uint64_t                                 worldSeed,
    bool                                     lowVramTier,
    std::vector<BedrockHostTerrainSampleV1>& coarseBuf,
    std::vector<BedrockHostTerrainSampleV1>& full64,
    LodSection&                              outSec
) noexcept {
    const int32_t originX = key.secX * static_cast<int32_t>(kSectionGridDim << key.detailLevel);
    const int32_t originZ = key.secZ * static_cast<int32_t>(kSectionGridDim << key.detailLevel);

    const auto cfg = core::SettingsManager::Instance().Snapshot();
    const bool enTrees = cfg.enableGeneratedTrees;
    const bool enDimFl = cfg.enableDimensionFlora;

    if (const BedrockHostApiV2* apiV2 = QueryHostApiV2(); apiV2 != nullptr && apiV2->SampleColumnGridV2 != nullptr) {
        // Exact 3D prepareHeights / getHeights for DL0 (4x4=16 chunks -> 100% 1:1 seam parity!),
        // ALL Nether & End rings (stack-only, fast!), and Desktop DL1..DL3 (8x8=64 sparse chunks!).
        // Fast coarse 2D for DL4..DL5 Overworld skyline (<0.5s 360-degree horizon!) & LowVram4GB DL1..DL5.
        const bool wantExact3d =
            (dimId == 1 || dimId == 2) ||
            (key.detailLevel == 0u) ||
            (!lowVramTier && key.detailLevel <= 2u);
        const uint32_t coarseDim =
            (key.detailLevel == 0u) ? kSectionGridDim
            : (wantExact3d ? 8u : ((key.detailLevel <= 3u) ? 16u : 8u));
        const uint32_t stepBlocks = (kSectionGridDim << key.detailLevel) / coarseDim;
        const uint32_t quality    = wantExact3d ? BEDROCK_SAMPLE_QUALITY_EXACT_3D : BEDROCK_SAMPLE_QUALITY_COARSE_2D;

        thread_local std::vector<BedrockHostColumnV2> tlsCoarseCols;
        thread_local std::vector<BedrockHostColumnV2> tlsFullCols;
        tlsCoarseCols.resize(static_cast<size_t>(coarseDim) * static_cast<size_t>(coarseDim));
        if (apiV2->SampleColumnGridV2(dimId, originX, originZ, stepBlocks, coarseDim, quality, tlsCoarseCols.data()) != 0) {
            if (tlsFullCols.size() != kSectionColumns) tlsFullCols.resize(kSectionColumns);
            ExpandCoarseColumnsV2To64x64(tlsCoarseCols.data(), coarseDim, dimId, tlsFullCols.data());
            BuildSectionFromHostColumnsV2(apiV2, dimId, key, tlsFullCols.data(), worldSeed, enTrees, enDimFl, outSec);
            return !outSec.Empty();
        }
    }

    if (dimId != 0 || hostApi == nullptr || hostApi->SampleTerrainGrid == nullptr) return false;
    const uint32_t coarseDim  = (key.detailLevel == 0u) ? kSectionGridDim : ((key.detailLevel <= 3u) ? 16u : 8u);
    const uint32_t stepBlocks = (kSectionGridDim << key.detailLevel) / coarseDim;

    coarseBuf.resize(static_cast<size_t>(coarseDim) * static_cast<size_t>(coarseDim));
    if (hostApi->SampleTerrainGrid(dimId, originX, originZ, stepBlocks, coarseDim, coarseBuf.data()) == 0) {
        return false;
    }
    if (full64.size() != kSectionColumns) full64.resize(kSectionColumns);
    ExpandCoarseSamplesTo64x64(coarseBuf.data(), coarseDim, full64.data());
    BuildSectionFromHostSamples(key, full64.data(), worldSeed, enTrees, outSec);
    return !outSec.Empty();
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
    const uint32_t genPoolMax  = (hw >= 8u) ? 2u : 1u;
    mAllowedGenWorkers.store(lowVramTier ? 1u : genPoolMax, std::memory_order_release);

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
            ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_LOWEST);
            HostGenLoop(i);
        });
    }
    mLivePatchThread = std::thread([this]() {
        ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        LivePatchLoop();
    });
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
    mLivePatchCv.notify_all();
    for (auto& th : mWorkers) {
        if (th.joinable()) th.join();
    }
    mWorkers.clear();
    for (auto& th : mHostGenThreads) {
        if (th.joinable()) th.join();
    }
    mHostGenThreads.clear();
    if (mLivePatchThread.joinable()) mLivePatchThread.join();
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
    const uint32_t genPoolMax = (hw >= 8u) ? 2u : 1u;
    mLowVramTier.store(lowVramTier, std::memory_order_release);
    mAllowedGenWorkers.store(lowVramTier ? 1u : genPoolMax, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        mResidentGpuKeys.clear();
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
    // Consistent lock order (mGenWriteMutex OUTSIDE mStateMutex, matching OnWorldOrDimensionChanged)
    {
        std::lock_guard<std::mutex> wlk(mGenWriteMutex);
        mPendingGenDbWrites.clear();
    }
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        mWorldEpoch.fetch_add(1u, std::memory_order_acq_rel);
        mDatabase.ClearGenSections();
        mCachedGenSectionCount.store(0u, std::memory_order_relaxed);
        mResidentGpuKeys.clear();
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
                // Bump epoch inside mStateMutex before releasing so in-flight workers cannot push stale sections into the new world
                mWorldEpoch.fetch_add(1u, std::memory_order_acq_rel);
                mDatabase.Close();
                mDbOpenDim = -999;
                mDesiredSections.clear();
                mResidentGpuKeys.clear();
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
        {
            std::lock_guard<std::mutex> llk(mLivePatchMutex);
            mLiveSnapshotQueue.clear();
        }
        if (const BedrockHostApiV2* apiV2 = QueryHostApiV2(); apiV2 != nullptr && apiV2->NotifyActiveWorldPath != nullptr && !detected.worldDir.empty()) {
            apiV2->NotifyActiveWorldPath(detected.worldDir.c_str());
        }
        core::LogFormat("INFO", "[LodManager] World switched: \"%s\" (%s) -> \"%s\" (%s) [locked=%d method=%s]",
                        oldName.c_str(), oldKey.c_str(),
                        detected.worldName.c_str(), detected.worldKey.c_str(),
                        detected.isLocked ? 1 : 0,
                        detected.detectMethod.empty() ? "none" : detected.detectMethod.c_str());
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
            (void)QueryHostApiV2();
            BedrockHostWorldMetaV1 hostMeta{};
            hostMeta.structSize = sizeof(hostMeta);
            bool haveHostMeta = false;
            bool     hasWorldLocked = false;
            {
                std::lock_guard<std::mutex> lk(mStateMutex);
                hasWorldLocked = !mActiveWorld.worldKey.empty() && mActiveWorld.isLocked;
            }
            uint64_t curHostEpoch = 0ull;
            if (const BedrockHostApiV1* hostApi = QueryHostApi()) {
                mHostApiConnected.store(true, std::memory_order_relaxed);
                if (hostApi->GetWorldEpoch != nullptr) {
                    curHostEpoch = hostApi->GetWorldEpoch();
                }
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

            const bool hostEpochChanged = (curHostEpoch != 0ull && curHostEpoch != mLastPolledHostEpoch.load(std::memory_order_relaxed));
            if (inWorld) {
                const bool isRemoteServer = (haveHostMeta && hostMeta.isLocalServer == 0u);
                mIsRemoteServer.store(isRemoteServer, std::memory_order_release);
                if (isRemoteServer) {
                    // Realm / multiplayer server: NEVER run local filesystem mtime_active fallback!
                    // Immediately lock to persistent remote_<sanitizedLevelName> (zero flicker, zero local-save pollution).
                    const std::string cleanName = SanitizeRemoteLevelName(hostMeta.levelName);
                    bedrock::ActiveWorldInfo remote{};
                    remote.worldKey     = cleanName.empty() ? std::string("remote_server") : (std::string("remote_") + cleanName);
                    remote.worldName    = (hostMeta.levelName[0] != '\0') ? std::string(hostMeta.levelName) : std::string("Remote Server");
                    remote.detectMethod = "remote_live";
                    remote.isLocalSave  = false;
                    remote.isLocked     = true;
                    ApplyDetectedWorld(remote);
                    mLastPolledHostEpoch.store(curHostEpoch, std::memory_order_relaxed);
                } else if (!hasWorldLocked || forced || hostEpochChanged) {
                    const char* expectedName = (haveHostMeta && hostMeta.levelName[0] != '\0') ? hostMeta.levelName : nullptr;
                    auto detected = bedrock::WorldKeyResolver::DetectActiveLocalWorld(true, expectedName);
                    if (detected.worldKey.empty() && haveHostMeta && hostMeta.levelName[0] != '\0') {
                        const std::string cleanName = SanitizeRemoteLevelName(hostMeta.levelName);
                        char keyBuf[160]{};
                        std::snprintf(keyBuf, sizeof(keyBuf), "host_%s_%llX",
                                      cleanName.empty() ? "world" : cleanName.c_str(),
                                      static_cast<unsigned long long>(hostMeta.randomSeed));
                        detected.worldKey     = keyBuf;
                        detected.worldName    = hostMeta.levelName;
                        detected.detectMethod = "host_api";
                        detected.isLocalSave  = false;
                        detected.isLocked     = true;
                    }
                    if (!detected.worldKey.empty()) {
                        ApplyDetectedWorld(detected);
                        if (detected.isLocked) {
                            mLastPolledHostEpoch.store(curHostEpoch, std::memory_order_relaxed);
                        }
                    }
                }
            } else {
                // On main menu (or within 2.5s cooldown after menu_exit): NEVER latch a closing save's WAL!
                if (nowMs >= mMenuExitCooldownUntilMs.load(std::memory_order_acquire) &&
                    haveHostMeta && hostMeta.isLocalServer != 0u && !hasWorldLocked) {
                    const char* expectedName = (hostMeta.levelName[0] != '\0') ? hostMeta.levelName : nullptr;
                    const auto detected = bedrock::WorldKeyResolver::DetectActiveLocalWorld(false, expectedName);
                    if (detected.isLocked) {
                        ApplyDetectedWorld(detected);
                    }
                }
            }
        }
        ::Sleep(250u);
    }
}

using FnGetExistingChunkLod = void(__fastcall*)(void* chunkSource, std::shared_ptr<void>* outChunk, const int32_t chunkPos[2]);

bool TryCallGetExistingChunkRawLod(void* chunkSrc, std::shared_ptr<void>* outPtr, int32_t cx, int32_t cz, uint32_t vidx) noexcept {
    if (chunkSrc == nullptr || outPtr == nullptr || !core::IsReadableUserMemory(chunkSrc, 16u)) return false;
    core::BeginSehProbe();
    bool ok = false;
    __try {
        void* const* vtbl = *reinterpret_cast<void* const* const*>(chunkSrc);
        if (vtbl != nullptr && core::IsReadableUserMemory(vtbl, static_cast<size_t>(vidx + 1u) * sizeof(void*))) {
            auto fn = reinterpret_cast<FnGetExistingChunkLod>(vtbl[vidx]);
            if (fn != nullptr) {
                const int32_t cp[2]{ cx, cz };
                fn(chunkSrc, outPtr, cp);
                ok = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    core::EndSehProbe();
    return ok;
}

bool IsChunkLoadedInSourceSafe(void* chunkSrc, int32_t cx, int32_t cz, uint32_t vidx = 3u) noexcept {
    std::shared_ptr<void> sp;
    if (!TryCallGetExistingChunkRawLod(chunkSrc, &sp, cx, cz, vidx)) {
        return false;
    }
    return (sp.get() != nullptr);
}

void LodManager::OnWorldOrDimensionChanged(int32_t newDimensionId) noexcept {
    // Zero synchronous disk I/O here (may run on Present/render thread): pause in-world fallback until
    // camera frames resume so menu_exit never latches a closed save, and let WorldPollerLoop re-detect!
    mInWorldActive.store(false, std::memory_order_release);
    mIsRemoteServer.store(false, std::memory_order_release);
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
        std::lock_guard<std::mutex> llk(mLivePatchMutex);
        mLiveSnapshotQueue.clear();
    }
    mLiveChunkSource.store(nullptr, std::memory_order_release);
    {
        std::lock_guard<std::mutex> mlk(mLiveMaskMutex);
        mLiveNativeChunks.clear();
    }
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        mDatabase.Close();
        mDbOpenDim = -999;
        // Clear active world on reset so the background poller detects the next entered world cleanly (never latching closed world!)
        mActiveWorld = bedrock::ActiveWorldInfo{};
        mDesiredSections.clear();
        mResidentGpuKeys.clear();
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

    // Quadtree concentric rings (DL 0..5) with exact AABB-overlap inclusion:
    //   DL0 (  64m): [max(0, nativeBlocks - 64) .. nativeBlocks + 320m (Desktop) / +192m (4GB)]
    //   DL1 ( 128m): [dl0Outer .. max(768m,  dl0Outer + 256m)]
    //   DL2 ( 256m): [dl1Outer .. max(1536m, dl1Outer + 512m)]
    //   DL3 ( 512m): [dl2Outer .. max(2560m, dl2Outer + 1024m)]
    //   DL4 (1024m): [0 .. maxR] (full-horizon coarse skyline + parent fallback)
    //   DL5 (2048m): [0 .. maxR] (when maxR > 2048m)
    const bool   lowVram     = mLowVramTier.load(std::memory_order_relaxed);
    const float  maxR        = std::clamp(targetLodBlocks, 256.0f, lowVram ? 4096.0f : 8192.0f);
    // Taper DL0 annulus width as nativeBlocks grows (e.g. 26+ RD) so total DL0 area stays safely inside
    // LodGpuArena with zero DL1/DL2 eviction thrash when changing render distance mid-session!
    const float  dl0Width    = lowVram
        ? std::clamp(192.0f - std::max(0.0f, nativeBlocks - 256.0f) * 0.35f, 128.0f, 192.0f)
        : std::clamp(320.0f - std::max(0.0f, nativeBlocks - 256.0f) * 0.55f, 160.0f, 320.0f);
    // Keep DL0 tiles resident all the way to the camera (dl0Inner = 0) so ANY asymmetrically unloaded
    // Realms chunk (even 6-8 chunks ahead during fast Elytra flight!) has an instant DL0 tile ready,
    // while HorizonRenderer skips drawing any DL0 section whose 4x4 chunks are 100% masked by live native chunks!
    const float  dl0Inner    = 0.0f;
    const float  dl0Outer    = std::min(maxR, nativeBlocks + dl0Width);
    const float  dl1Outer    = std::min(maxR, std::max(768.0f,  dl0Outer + 256.0f));
    const float  dl2Outer    = std::min(maxR, std::max(1536.0f, dl1Outer + 512.0f));
    const float  dl3Outer    = std::min(maxR, std::max(2560.0f, dl2Outer + 1024.0f));
    const size_t maxSections = lowVram ? 640u : 2048u;

    const float ringInner[6] = { dl0Inner, dl0Outer, dl1Outer, dl2Outer, 0.0f, 0.0f };
    const float ringOuter[6] = { dl0Outer, dl1Outer, dl2Outer, dl3Outer, maxR, maxR };

    struct RingCand {
        SectionPriority prio;
        SectionKey      key;
    };
    std::vector<RingCand> allCands;
    allCands.reserve(maxSections + 256u);

    for (uint8_t dl = 0u; dl < 6u; ++dl) {
        const float rInner = ringInner[dl];
        const float rOuter = ringOuter[dl];
        if (rOuter <= rInner) continue;
        // Skip DL5 when maxR <= 2048m (DL4 already covers 2048m in ~21 tiny tiles!)
        if (dl == 5u && maxR <= 2048.0f) continue;

        const int32_t secBlocks = static_cast<int32_t>(kSectionGridDim) << dl;
        const float   secSizeF  = static_cast<float>(secBlocks);
        const int32_t cSx = FloorDivPow2(static_cast<int32_t>(std::floor(camPos[0])), 6 + dl);
        const int32_t cSz = FloorDivPow2(static_cast<int32_t>(std::floor(camPos[2])), 6 + dl);
        const int32_t rad = static_cast<int32_t>(std::ceil(rOuter / secSizeF)) + 1;

        for (int32_t dz = -rad; dz <= rad; ++dz) {
            for (int32_t dx = -rad; dx <= rad; ++dx) {
                const int32_t sx   = cSx + dx;
                const int32_t sz   = cSz + dz;
                const float   minX = static_cast<float>(sx) * secSizeF;
                const float   maxX = minX + secSizeF;
                const float   minZ = static_cast<float>(sz) * secSizeF;
                const float   maxZ = minZ + secSizeF;

                // Exact AABB-vs-annulus overlap: NEVER skip a DL0 tile merely because its center < nativeBlocks!
                const float nearX   = std::clamp(camPos[0], minX, maxX);
                const float nearZ   = std::clamp(camPos[2], minZ, maxZ);
                const float minDist = std::hypot(nearX - camPos[0], nearZ - camPos[2]);
                if (minDist > rOuter) continue;

                if (rInner > 0.0f) {
                    const float farX    = (std::fabs(minX - camPos[0]) > std::fabs(maxX - camPos[0])) ? minX : maxX;
                    const float farZ    = (std::fabs(minZ - camPos[2]) > std::fabs(maxZ - camPos[2])) ? minZ : maxZ;
                    const float maxDist = std::hypot(farX - camPos[0], farZ - camPos[2]);
                    if (maxDist < rInner) continue;
                }

                const SectionKey k{ dl, sx, sz };
                const SectionPriority prio = ComputeSectionWaveAndScore(
                    k, camPos[0], camPos[2], mCamFwdXZ[0], mCamFwdXZ[1], nativeBlocks
                );
                allCands.push_back(RingCand{ prio, k });
            }
        }
    }

    // Strict 4-tier global sort: Tier 0 (near DL0) -> Tier 1 (DL1) -> Tier 2 (DL4..DL5 skyline) -> Tier 3 (DL2..DL3)
    std::sort(allCands.begin(), allCands.end(), [](const RingCand& a, const RingCand& b) {
        return PriorityLess(a.prio, b.prio);
    });

    // Build next desired vector atomically and swap so CopyDesiredSections NEVER sees a half-built/empty ring set!
    const size_t cap = std::min(allCands.size(), maxSections);
    std::vector<SectionKey> nextDesired;
    nextDesired.reserve(cap);

    for (size_t i = 0u; i < cap; ++i) {
        const SectionKey& k = allCands[i].key;
        nextDesired.push_back(k);
        // Skip any section already resident in LodGpuArena (eliminates redundant reload thrash every 32m!)
        if (mResidentGpuKeys.find(k) != mResidentGpuKeys.end()) continue;
        if (mInFlightKeys.find(k) == mInFlightKeys.end() &&
            mHostGenQueuedKeys.find(k) == mHostGenQueuedKeys.end() &&
            mMissingDbKeys.find(k) == mMissingDbKeys.end() &&
            mLoadQueue.size() < 4096u) {
            mInFlightKeys.insert(k);
            mLoadQueue.push_back(k);
        }
    }
    mDesiredSections.swap(nextDesired);
    mDbQueueDepth.store(static_cast<uint32_t>(mLoadQueue.size()), std::memory_order_relaxed);
}

void LodManager::UpdateCameraAndBudget(
    const float camPos[3],
    const float camFwdXZ[2],
    float       nativeRenderDistBlocks,
    float       targetLodDistBlocks,
    bool        lowVramTier
) noexcept {
    // G-06: Guard against NaN/Inf before std::floor / int32_t casts
    if (camPos == nullptr ||
        !std::isfinite(camPos[0]) || !std::isfinite(camPos[1]) || !std::isfinite(camPos[2]) ||
        !std::isfinite(nativeRenderDistBlocks) || !std::isfinite(targetLodDistBlocks)) {
        return;
    }

    // O(1) render-thread update: ZERO synchronous filesystem I/O (WorldPollerLoop handles all disk probes!)
    mLowVramTier.store(lowVramTier, std::memory_order_relaxed);
    MarkInWorldActive(true);

    const float clampedX = std::clamp(camPos[0], -30000000.0f, 30000000.0f);
    const float clampedZ = std::clamp(camPos[2], -30000000.0f, 30000000.0f);
    const int32_t cx = FloorDivPow2(static_cast<int32_t>(std::floor(clampedX)), 5); // 32m hysteresis
    const int32_t cz = FloorDivPow2(static_cast<int32_t>(std::floor(clampedZ)), 5);

    bool needWake = false;
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        mCamPos[0]       = clampedX;
        mCamPos[1]       = std::clamp(camPos[1], -512.0f, 4096.0f);
        mCamPos[2]       = clampedZ;
        if (camFwdXZ != nullptr && std::isfinite(camFwdXZ[0]) && std::isfinite(camFwdXZ[1])) {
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
            RebuildDesiredRingSetLocked(mCamPos, nativeRenderDistBlocks, targetLodDistBlocks);
            needWake = !mLoadQueue.empty();
        }
    }
    if (needWake) mWorkerCv.notify_all();
}

void LodManager::SetActiveDimChunkSource(void* dimChunkSource) noexcept {
    if (dimChunkSource != nullptr) {
        mLiveChunkSource.store(dimChunkSource, std::memory_order_release);
    }
}

void LodManager::NotifyLiveChunkBuilt(int32_t cx, int32_t cy, int32_t cz, void* chunkSource) noexcept {
    // Runs on Mojang's RenderChunkBuilder::build worker threads: NEVER block on mStateMutex!
    if (chunkSource != nullptr) {
        mLiveChunkSource.store(chunkSource, std::memory_order_release);
    }
    {
        const uint64_t nowMs = ::GetTickCount64();
        const int32_t  subIdx = std::clamp(cy + 4, 0, 23);
        const uint32_t subBit = 1u << static_cast<uint32_t>(subIdx);
        std::unique_lock<std::mutex> mlk(mLiveMaskMutex, std::try_to_lock);
        if (mlk.owns_lock()) {
            auto& entry = mLiveNativeChunks[Chunk2DKey{ cx, cz }];
            if (entry.firstSeenMs == 0ull) entry.firstSeenMs = nowMs;
            entry.subchunkBits   |= subBit;
            entry.lastSeenMs      = nowMs;
            entry.builtByRenderer = true;
        }
    }
    const SectionKey k{ 0u, FloorDiv4(cx), FloorDiv4(cz) };
    bool needWake = false;
    {
        std::unique_lock<std::mutex> lk(mStateMutex, std::try_to_lock);
        if (!lk.owns_lock()) return;
        const bool isKnownReal = (mKnownRealSections.find(k) != mKnownRealSections.end());
        if (!isKnownReal) {
            if (mDirtyLiveDl0Sections.size() < 256u) {
                mDirtyLiveDl0Sections.insert(k);
            }
            mIncrementalSeedNeeded.store(true, std::memory_order_release);
        }
        // Skip redundant DB reload if this real section is already resident in GPU arena!
        if (isKnownReal && mResidentGpuKeys.find(k) != mResidentGpuKeys.end()) {
            return;
        }
        if (mInFlightKeys.find(k) == mInFlightKeys.end() &&
            mMissingDbKeys.find(k) == mMissingDbKeys.end() &&
            mLoadQueue.size() < 2048u) {
            mInFlightKeys.insert(k);
            mLoadQueue.push_back(k);
            mDbQueueDepth.store(static_cast<uint32_t>(mLoadQueue.size()), std::memory_order_relaxed);
            needWake = true;
        }
    }
    if (needWake) mWorkerCv.notify_one();
}

void LodManager::NotifyLiveBlockChanged(int32_t bx, int32_t by, int32_t bz, void* chunkSource) noexcept {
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
    NotifyLiveChunkBuilt(bx >> 4, by >> 4, bz >> 4, chunkSource);
}

void LodManager::BuildNativeChunkMask(
    const float camPos[3],
    float       nativeRenderDistBlocks,
    bool        probeUnloadNow,
    int32_t&    outOriginChunkX,
    int32_t&    outOriginChunkZ,
    uint32_t    outMask128x128[128u * 128u]
) noexcept {
    const int32_t camCx = static_cast<int32_t>(std::floor(camPos[0] / 16.0f));
    const int32_t camCz = static_cast<int32_t>(std::floor(camPos[2] / 16.0f));
    outOriginChunkX = camCx - 64;
    outOriginChunkZ = camCz - 64;
    std::memset(outMask128x128, 0, 128u * 128u * sizeof(uint32_t));

    const uint64_t nowMs   = ::GetTickCount64();
    const int32_t  dimId   = mActiveDimId.load(std::memory_order_relaxed);
    const bool     inWorld = mInWorldActive.load(std::memory_order_acquire);
    const uint32_t scanRad = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(std::ceil(nativeRenderDistBlocks / 16.0f)) + 8, 18, 63));

    static thread_local std::vector<uint32_t>   sHostGrid;
    static thread_local std::vector<Chunk2DKey> sEvictKeys;
    if (sHostGrid.size() != 128u * 128u) {
        sHostGrid.assign(128u * 128u, 0u);
    }
    sEvictKeys.clear();

    if (probeUnloadNow && inWorld) {
        int32_t hostLoaded = -1;
        // 1. Primary path: Authoritative Priority-5 BedrockInjector.dll Dimension::mChunkSource query (Realms & Local!)
        if (const BedrockHostApiV2* api2 = QueryHostApiV2();
            api2 != nullptr &&
            api2->structSize >= (offsetof(BedrockHostApiV2, QueryLoadedChunkGridV2) + sizeof(api2->QueryLoadedChunkGridV2)) &&
            api2->QueryLoadedChunkGridV2 != nullptr) {
            hostLoaded = api2->QueryLoadedChunkGridV2(
                dimId, outOriginChunkX, outOriginChunkZ, 128u,
                camCx, camCz, scanRad, sHostGrid.data()
            );
        }

        // 2. Standalone fallback (when BedrockInjector.dll is absent): query captured Dimension::mChunkSource directly
        if (hostLoaded < 0) {
            void* const srcPtr = mLiveChunkSource.load(std::memory_order_acquire);
            if (srcPtr != nullptr) {
                std::memset(sHostGrid.data(), 0, 128u * 128u * sizeof(uint32_t));
                int32_t found = 0;
                const int32_t r = static_cast<int32_t>(scanRad);
                for (int32_t dz = -r; dz <= r; ++dz) {
                    const int32_t lz = (camCz + dz) - outOriginChunkZ;
                    if (lz < 0 || lz >= 128) continue;
                    for (int32_t dx = -r; dx <= r; ++dx) {
                        const int32_t lx = (camCx + dx) - outOriginChunkX;
                        if (lx < 0 || lx >= 128) continue;
                        if (IsChunkLoadedInSourceSafe(srcPtr, camCx + dx, camCz + dz, 3u)) {
                            sHostGrid[static_cast<size_t>(lz) * 128u + static_cast<size_t>(lx)] = 0x80000000u;
                            ++found;
                        }
                    }
                }
                hostLoaded = found;
            }
        }

        mLastHostLoadedChunks.store(hostLoaded, std::memory_order_relaxed);

        if (hostLoaded >= 0) {
            // Reconcile mLiveNativeChunks directly against authoritative live Dimension::mChunkSource grid:
            //   - Any chunk NOT in Dimension::mChunkSource -> EVICT INSTANTLY (0 void moat on Realms unloads!).
            //   - Any chunk within +/-4 chunks of camera -> MASK FULL COLUMN IMMEDIATELY (0 close-range LOD overlap!).
            //   - Any interior chunk (all 8 neighbors loaded in Dimension::mChunkSource) -> track & settle to FULL COLUMN
            //     after 300ms (catches chunks loaded BEFORE hook attach, while letting Realms upper tree subchunks arrive!).
            //   - Outer 1-chunk lighting/neighbor apron -> ONLY mask if RenderChunkBuilder explicitly built it
            //     (prevents 1-chunk moat on Realms' unrendered neighbor-lighting border!).
            auto hasLoadedBit = [&](int32_t x, int32_t z) noexcept -> bool {
                if (x < 0 || x >= 128 || z < 0 || z >= 128) return false;
                return (sHostGrid[static_cast<size_t>(z) * 128u + static_cast<size_t>(x)] & 0x80000000u) != 0u;
            };

            std::lock_guard<std::mutex> mlk(mLiveMaskMutex);
            for (const auto& [k, _] : mLiveNativeChunks) {
                const int32_t lx = k.cx - outOriginChunkX;
                const int32_t lz = k.cz - outOriginChunkZ;
                if (!hasLoadedBit(lx, lz)) {
                    sEvictKeys.push_back(k);
                }
            }
            for (const auto& ek : sEvictKeys) {
                mLiveNativeChunks.erase(ek);
            }

            const int32_t r = static_cast<int32_t>(scanRad);
            for (int32_t dz = -r; dz <= r; ++dz) {
                const int32_t cz = camCz + dz;
                const int32_t lz = cz - outOriginChunkZ;
                if (lz < 0 || lz >= 128) continue;
                for (int32_t dx = -r; dx <= r; ++dx) {
                    const int32_t cx = camCx + dx;
                    const int32_t lx = cx - outOriginChunkX;
                    if (lx < 0 || lx >= 128) continue;
                    const uint32_t hostVal = sHostGrid[static_cast<size_t>(lz) * 128u + static_cast<size_t>(lx)];
                    if ((hostVal & 0x80000000u) == 0u) continue;

                    const bool isNearCam = (std::abs(dx) <= 4 && std::abs(dz) <= 4);
                    const bool isInterior = !isNearCam &&
                        hasLoadedBit(lx - 1, lz - 1) && hasLoadedBit(lx, lz - 1) && hasLoadedBit(lx + 1, lz - 1) &&
                        hasLoadedBit(lx - 1, lz    ) &&                             hasLoadedBit(lx + 1, lz    ) &&
                        hasLoadedBit(lx - 1, lz + 1) && hasLoadedBit(lx, lz + 1) && hasLoadedBit(lx + 1, lz + 1);

                    if (isNearCam) {
                        auto& e = mLiveNativeChunks[Chunk2DKey{ cx, cz }];
                        if (e.firstSeenMs == 0ull) e.firstSeenMs = nowMs;
                        e.subchunkBits |= 0x80000000u;
                        e.lastSeenMs    = nowMs;
                    } else if (isInterior) {
                        auto& e = mLiveNativeChunks[Chunk2DKey{ cx, cz }];
                        if (e.firstSeenMs == 0ull) e.firstSeenMs = nowMs;
                        e.subchunkBits |= (hostVal & 0x00FFFFFFu);
                        e.lastSeenMs    = nowMs;
                    } else {
                        // Outer 1-chunk lighting/neighbor apron: only keep if RenderChunkBuilder actually built it
                        auto it = mLiveNativeChunks.find(Chunk2DKey{ cx, cz });
                        if (it != mLiveNativeChunks.end() && it->second.builtByRenderer) {
                            it->second.subchunkBits |= (hostVal & 0x00FFFFFFu);
                            it->second.lastSeenMs    = nowMs;
                        }
                    }
                }
            }
        } else {
            // Neither Host API nor direct ChunkSource available: prune strictly beyond render radius
            const int32_t maxRad = static_cast<int32_t>(scanRad);
            std::lock_guard<std::mutex> mlk(mLiveMaskMutex);
            for (const auto& [k, _] : mLiveNativeChunks) {
                if (std::abs(k.cx - camCx) > maxRad || std::abs(k.cz - camCz) > maxRad) {
                    sEvictKeys.push_back(k);
                }
            }
            for (const auto& ek : sEvictKeys) {
                mLiveNativeChunks.erase(ek);
            }
        }
    }

    // Pack 128x128 GPU mask & settle mature interior/built chunks to FULL_COLUMN (bit 31)
    uint32_t maskedCount = 0u;
    {
        std::lock_guard<std::mutex> mlk(mLiveMaskMutex);
        for (auto& [k, e] : mLiveNativeChunks) {
            const int32_t lx = k.cx - outOriginChunkX;
            const int32_t lz = k.cz - outOriginChunkZ;
            if (lx < 0 || lx >= 128 || lz < 0 || lz >= 128) continue;
            if ((e.subchunkBits & 0x80000000u) == 0u && e.firstSeenMs != 0ull && (nowMs - e.firstSeenMs) >= 300ull) {
                e.subchunkBits |= 0x80000000u;
            }
            if (e.subchunkBits != 0u) {
                outMask128x128[static_cast<size_t>(lz) * 128u + static_cast<size_t>(lx)] = e.subchunkBits;
                ++maskedCount;
            }
        }
    }
    mLastMaskedChunks.store(maskedCount, std::memory_order_relaxed);
}

void LodManager::OnLiveChunkSnapshot(const BedrockLodLiveChunkV1& snapshot) noexcept {
    if (!mRunning.load(std::memory_order_acquire) ||
        snapshot.structSize != sizeof(BedrockLodLiveChunkV1) ||
        snapshot.spanCount == 0u ||
        snapshot.spanCount > BEDROCK_LOD_LIVE_MAX_SPANS) {
        return;
    }
    {
        const uint64_t nowMs = ::GetTickCount64();
        std::unique_lock<std::mutex> mlk(mLiveMaskMutex, std::try_to_lock);
        if (mlk.owns_lock()) {
            auto& entry = mLiveNativeChunks[Chunk2DKey{ snapshot.chunkX, snapshot.chunkZ }];
            if (entry.firstSeenMs == 0ull) entry.firstSeenMs = nowMs;
            entry.subchunkBits   |= (snapshot.subchunkMask & 0x00FFFFFFu);
            entry.lastSeenMs      = nowMs;
            entry.builtByRenderer = true;
        }
    }
    CompactLiveChunk compact{};
    compact.chunkX       = snapshot.chunkX;
    compact.chunkZ       = snapshot.chunkZ;
    compact.dimId        = snapshot.dimId;
    compact.subchunkMask = snapshot.subchunkMask;
    compact.isBlockEdit  = ((snapshot._pad0 & 1u) != 0u);
    std::memcpy(compact.colOffsets, snapshot.colOffsets, sizeof(compact.colOffsets));
    compact.spans.assign(snapshot.spans, snapshot.spans + snapshot.spanCount);
    {
        std::lock_guard<std::mutex> lk(mLivePatchMutex);
        // Replace existing queued snapshot for the same chunk, or append up to bounded 512-chunk queue
        for (auto& existing : mLiveSnapshotQueue) {
            if (existing.chunkX == compact.chunkX && existing.chunkZ == compact.chunkZ && existing.dimId == compact.dimId) {
                const bool wasEdit = existing.isBlockEdit;
                existing = std::move(compact);
                existing.isBlockEdit = existing.isBlockEdit || wasEdit;
                mLivePatchCv.notify_one();
                return;
            }
        }
        if (mLiveSnapshotQueue.size() >= 512u) {
            mLiveSnapshotQueue.pop_front();
        }
        mLiveSnapshotQueue.push_back(std::move(compact));
    }
    mLivePatchCv.notify_one();
}

void LodManager::RequestSectionLoad(const SectionKey& key) noexcept {
    bool needWake = false;
    {
        std::lock_guard<std::mutex> lk(mStateMutex);
        if (mActiveWorld.worldKey.empty()) return;
        mResidentGpuKeys.erase(key); // Caller verified section is absent from GPU arena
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

void LodManager::NotifySectionUploaded(const SectionKey& key) noexcept {
    std::lock_guard<std::mutex> lk(mStateMutex);
    mResidentGpuKeys.insert(key);
}

void LodManager::NotifySectionEvicted(const SectionKey& key) noexcept {
    std::lock_guard<std::mutex> lk(mStateMutex);
    mResidentGpuKeys.erase(key);
}

void LodManager::ClearResidentGpuKeys() noexcept {
    std::lock_guard<std::mutex> lk(mStateMutex);
    mResidentGpuKeys.clear();
    mLastRingCx = 0x7FFFFFFF;
    mLastRingCz = 0x7FFFFFFF;
}

void LodManager::PushReadyUploadLocked(ReadySectionUpload&& up, size_t maxReady) noexcept {
    // Deduplicate: replace any pending upload for the same section key in place
    for (auto& existing : mReadyUploads) {
        if (existing.key == up.key) {
            existing = std::move(up);
            mInFlightKeys.insert(existing.key);
            return;
        }
    }
    if (mReadyUploads.size() < maxReady) {
        mInFlightKeys.insert(up.key);
        mReadyUploads.push_back(std::move(up));
        return;
    }
    // Queue full: evict the strictly lowest-priority pending upload if incoming has higher priority (prevents DL0 starvation!)
    const SectionPriority incPrio = ComputeSectionWaveAndScore(
        up.key, mCamPos[0], mCamPos[2], mCamFwdXZ[0], mCamFwdXZ[1], mNativeBlocks
    );
    size_t worstIdx = mReadyUploads.size();
    SectionPriority worstPrio = incPrio;
    for (size_t i = 0u; i < mReadyUploads.size(); ++i) {
        const SectionPriority p = ComputeSectionWaveAndScore(
            mReadyUploads[i].key, mCamPos[0], mCamPos[2], mCamFwdXZ[0], mCamFwdXZ[1], mNativeBlocks
        );
        if (PriorityLess(worstPrio, p)) {
            worstPrio = p;
            worstIdx  = i;
        }
    }
    if (worstIdx < mReadyUploads.size()) {
        mInFlightKeys.erase(mReadyUploads[worstIdx].key);
        mInFlightKeys.insert(up.key);
        mReadyUploads[worstIdx] = std::move(up);
    } else {
        mInFlightKeys.erase(up.key);
    }
}

void LodManager::DrainReadyUploads(std::vector<ReadySectionUpload>& outUploads, uint32_t maxCount) noexcept {
    outUploads.clear();
    std::lock_guard<std::mutex> lk(mStateMutex);
    // Strict 4-tier priority dequeue on mReadyUploads (no blind FIFO!)
    while (!mReadyUploads.empty() && outUploads.size() < maxCount) {
        size_t bestIdx = 0u;
        SectionPriority bestPrio{ 255u, 1e30f };
        for (size_t i = 0u; i < mReadyUploads.size(); ++i) {
            const SectionPriority prio = ComputeSectionWaveAndScore(
                mReadyUploads[i].key, mCamPos[0], mCamPos[2], mCamFwdXZ[0], mCamFwdXZ[1], mNativeBlocks
            );
            if (PriorityLess(prio, bestPrio)) {
                bestPrio = prio;
                bestIdx  = i;
            }
        }
        mInFlightKeys.erase(mReadyUploads[bestIdx].key);
        outUploads.push_back(std::move(mReadyUploads[bestIdx]));
        if (bestIdx + 1u < mReadyUploads.size()) {
            mReadyUploads[bestIdx] = std::move(mReadyUploads.back());
        }
        mReadyUploads.pop_back();
    }
}

void LodManager::RequeueReadyUpload(ReadySectionUpload&& up) noexcept {
    std::lock_guard<std::mutex> lk(mStateMutex);
    // Bound retries so temporarily un-uploadable sections NEVER clog mReadyUploads / deadlock mInFlightKeys!
    if (++up.retryCount > 6u) {
        mInFlightKeys.erase(up.key);
        return;
    }
    const size_t maxReady = mLowVramTier.load(std::memory_order_relaxed) ? 96u : 320u;
    PushReadyUploadLocked(std::move(up), maxReady);
}

void LodManager::EnqueueRealUpgradeLocked(const SectionKey& key, bool isCompleteReal) noexcept {
    mMissingDbKeys.erase(key);
    mResidentGpuKeys.erase(key); // Allow freshly committed real chunks to upgrade existing gen/partial GPU slices!
    if (isCompleteReal) {
        mKnownRealSections.insert(key);
    }
    if (mHostGenQueuedKeys.erase(key) > 0u) {
        auto it = std::find(mHostGenQueue.begin(), mHostGenQueue.end(), key);
        if (it != mHostGenQueue.end()) {
            *it = mHostGenQueue.back();
            mHostGenQueue.pop_back();
            mHostGenQueueDepth.store(static_cast<uint32_t>(mHostGenQueue.size()), std::memory_order_relaxed);
        }
    }
    // Always re-enqueue currently desired keys into mLoadQueue (strict priority dequeue picks Tier 0 DL0 first!)
    const bool isDesired = (std::find(mDesiredSections.begin(), mDesiredSections.end(), key) != mDesiredSections.end());
    if (isDesired && mLoadQueue.size() < 4096u) {
        if (mInFlightKeys.insert(key).second) {
            mLoadQueue.push_back(key);
            mDbQueueDepth.store(static_cast<uint32_t>(mLoadQueue.size()), std::memory_order_relaxed);
        }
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

    const BedrockHostApiV2* apiV2   = QueryHostApiV2();
    const BedrockHostApiV1* hostApi = QueryHostApi();
    if ((apiV2 == nullptr || apiV2->SampleColumnGridV2 == nullptr) &&
        (hostApi == nullptr || hostApi->SampleTerrainGrid == nullptr)) return;
    if (mParityLoggedEpoch.exchange(curEpoch, std::memory_order_acq_rel) == curEpoch) return;

    const int32_t originX = realDl0Sec.key.secX * static_cast<int32_t>(kSectionGridDim);
    const int32_t originZ = realDl0Sec.key.secZ * static_cast<int32_t>(kSectionGridDim);

    double sumAbsErr = 0.0;
    int32_t maxAbsErr = 0;
    uint32_t waterMatch = 0u;
    uint32_t compared = 0u;
    int32_t s0x = 0, s0z = 0, s0RealY = 0, s0GenY = 0;
    int s0RealW = 0, s0GenW = 0;
    bool used3dV2 = false;

    if (apiV2 != nullptr && apiV2->SampleColumnGridV2 != nullptr) {
        std::vector<BedrockHostColumnV2> genCols(kSectionColumns);
        if (apiV2->SampleColumnGridV2(0, originX, originZ, 1u, kSectionGridDim, BEDROCK_SAMPLE_QUALITY_EXACT_3D, genCols.data()) != 0) {
            used3dV2 = true;
            for (const auto& rc : cols) {
                const auto& gc = genCols[rc.lz * kSectionGridDim + rc.lx];
                if (gc.spanCount == 0u) continue;
                const auto& topSp = gc.spans[gc.spanCount - 1u];
                const bool genWater = (topSp.flags & BEDROCK_SPAN_FLAG_WATER) != 0u;
                const int32_t genTopY = static_cast<int32_t>(topSp.yTop);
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
        }
    }
    if (!used3dV2 && hostApi != nullptr && hostApi->SampleTerrainGrid != nullptr) {
        std::vector<BedrockHostTerrainSampleV1> genSamples(kSectionColumns);
        if (hostApi->SampleTerrainGrid(0, originX, originZ, 1u, kSectionGridDim, genSamples.data()) == 0) return;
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
    }
    if (compared > 0u) {
        const auto meta = HostWorldMeta();
        core::LogFormat(
            "INFO",
            "[HostGenParity] mode=%s world=\"%s\" sec=(%d,%d) samples=%u avgAbsErrY=%.1f maxAbsErrY=%d waterMatch=%u/%u sample0=(%d,%d realY=%d genY=%d realW=%d genW=%d)",
            used3dV2 ? "3D_EXACT_V2" : "2D_V1",
            meta.levelName[0] ? meta.levelName : "unknown",
            realDl0Sec.key.secX, realDl0Sec.key.secZ,
            compared, sumAbsErr / static_cast<double>(compared), maxAbsErr,
            waterMatch, compared, s0x, s0z, s0RealY, s0GenY, s0RealW, s0GenW
        );
    }
}

void LodManager::WorkerLoop() {
    // Dedicated fast SQLite + per-column hybrid merge + greedy-meshing worker pool
    std::vector<BedrockHostTerrainSampleV1> hybridCoarseBuf;
    std::vector<BedrockHostTerrainSampleV1> hybridFull64(kSectionColumns);

    while (mRunning.load(std::memory_order_acquire)) {
        SectionKey key{};
        int32_t  dimId      = 0;
        uint32_t startEpoch = 0u;
        uint64_t worldSeed  = 0ull;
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
            // Strict 4-tier priority dequeue on mLoadQueue (no blind FIFO!)
            const float camX    = mCamPos[0];
            const float camZ    = mCamPos[2];
            const float fwdX    = mCamFwdXZ[0];
            const float fwdZ    = mCamFwdXZ[1];
            const float natBlks = mNativeBlocks;
            size_t bestIdx = 0u;
            SectionPriority bestPrio{ 255u, 1e30f };
            for (size_t i = 0u; i < mLoadQueue.size(); ++i) {
                const SectionPriority prio = ComputeSectionWaveAndScore(
                    mLoadQueue[i], camX, camZ, fwdX, fwdZ, natBlks
                );
                if (PriorityLess(prio, bestPrio)) { bestPrio = prio; bestIdx = i; }
            }
            key = mLoadQueue[bestIdx];
            mLoadQueue[bestIdx] = mLoadQueue.back();
            mLoadQueue.pop_back();
            mDbQueueDepth.store(static_cast<uint32_t>(mLoadQueue.size()), std::memory_order_relaxed);
            dimId      = mActiveDimId.load(std::memory_order_relaxed);
            startEpoch = mWorldEpoch.load(std::memory_order_acquire);
            worldSeed  = static_cast<uint64_t>(mHostMeta.randomSeed);
            if (!EnsureDatabaseOpenForDim(dimId)) {
                mInFlightKeys.erase(key);
                continue;
            }
        }

        const auto cfg = core::SettingsManager::Instance().Snapshot();
        const bool lowVramNow = mLowVramTier.load(std::memory_order_relaxed);
        // Disable HostGen on Realms / remote servers (isLocalServer == 0) so stale local seeds never paint phantom hills!
        const bool allowHostGen = cfg.enableHostWorldGen &&
            !mIsRemoteServer.load(std::memory_order_acquire) &&
            HasSamplerForDimension(mHostSamplerMask.load(std::memory_order_acquire), dimId);

        LodSection sec{};
        const bool fromRealDb = mDatabase.GetSection(key, sec) && !sec.Empty();
        bool haveSection      = fromRealDb;
        bool isCompleteReal   = false;
        if (fromRealDb) {
            if (key.detailLevel == 0u) {
                RunHostGenParityCheckIfNeeded(sec, dimId);
            }
            const uint32_t emptyCols = CountEmptyColumns(sec);
            isCompleteReal = (emptyCols == 0u);
            // Per-Column Hybrid Merge: fill unexplored void columns in partial real DL0..DL3 sections
            // with matching HostWorldGen spans so explored edges never form sheer rectangular cliffs!
            if (emptyCols > 0u && key.detailLevel <= 3u && allowHostGen) {
                LodSection genSec{};
                bool haveGen = mDatabase.GetGenSection(key, genSec) && !genSec.Empty();
                if (!haveGen) {
                    if (const BedrockHostApiV1* hostApi = QueryHostApi()) {
                        if (GenerateHostSectionForKey(hostApi, dimId, key, worldSeed, lowVramNow, hybridCoarseBuf, hybridFull64, genSec)) {
                            haveGen = true;
                            std::lock_guard<std::mutex> wlk(mGenWriteMutex);
                            if (mWorldEpoch.load(std::memory_order_acquire) == startEpoch) {
                                mPendingGenDbWrites.push_back(genSec);
                                FlushPendingGenWritesLocked(false);
                            }
                        }
                    }
                }
                if (haveGen) {
                    LodSection mergedSec{};
                    MergeRealAndGenSections(sec, genSec, mergedSec);
                    sec = std::move(mergedSec);
                }
            }
        }

        if (!haveSection) {
            if (allowHostGen) {
                if (mDatabase.GetGenSection(key, sec) && !sec.Empty()) {
                    haveSection = true;
                } else {
                    // Hand off cleanly to parallel lock-free HostGenLoop (ZERO try_lock dropping!)
                    bool pushed = false;
                    {
                        std::lock_guard<std::mutex> slk(mStateMutex);
                        if (mWorldEpoch.load(std::memory_order_acquire) == startEpoch) {
                            mInFlightKeys.erase(key);
                            if (mHostGenQueuedKeys.find(key) == mHostGenQueuedKeys.end() && mHostGenQueue.size() < 4096u) {
                                mHostGenQueuedKeys.insert(key);
                                mHostGenQueue.push_back(key);
                                mHostGenQueueDepth.store(static_cast<uint32_t>(mHostGenQueue.size()), std::memory_order_relaxed);
                                pushed = true;
                            }
                        }
                    }
                    if (pushed) mHostGenCv.notify_one();
                    continue;
                }
            }
        }

        if (!haveSection) {
            std::lock_guard<std::mutex> slk(mStateMutex);
            if (mWorldEpoch.load(std::memory_order_acquire) == startEpoch) {
                mInFlightKeys.erase(key);
                // NEVER permanently blacklist Overworld/Nether/End sections while HostWorldGen is enabled — even if
                // the host sampler hasn't finished hooking on frame 0, they must stay eligible once it locks!
                if (!cfg.enableHostWorldGen || dimId < 0 || dimId > 2) {
                    mMissingDbKeys.insert(key);
                }
            }
            continue;
        }

        if (mWorldEpoch.load(std::memory_order_acquire) != startEpoch) continue;

        SectionMeshResult mesh{};
        LodMesher::BuildSectionMesh(sec, mesh, cfg.enableProceduralFlora, mLowVramTier.load(std::memory_order_relaxed));
        if (mesh.opaqueQuads.empty() && mesh.waterQuads.empty()) {
            std::lock_guard<std::mutex> slk(mStateMutex);
            if (mWorldEpoch.load(std::memory_order_acquire) == startEpoch) {
                mInFlightKeys.erase(key);
                if (isCompleteReal) mKnownRealSections.insert(key);
            }
            continue;
        }

        ReadySectionUpload up{};
        up.key = key;
        up.quads.reserve(mesh.opaqueQuads.size() + mesh.waterQuads.size());
        up.quads.insert(up.quads.end(), mesh.opaqueQuads.begin(), mesh.opaqueQuads.end());
        up.quads.insert(up.quads.end(), mesh.waterQuads.begin(), mesh.waterQuads.end());
        std::memcpy(up.maxHeightMap, mesh.maxHeightMap, sizeof(up.maxHeightMap));
        std::memcpy(up.topColorMap, mesh.topColorMap, sizeof(up.topColorMap));

        {
            std::lock_guard<std::mutex> slk(mStateMutex);
            if (mWorldEpoch.load(std::memory_order_acquire) == startEpoch) {
                if (isCompleteReal) mKnownRealSections.insert(key);
                const size_t maxReady = mLowVramTier.load(std::memory_order_relaxed) ? 96u : 320u;
                PushReadyUploadLocked(std::move(up), maxReady);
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
    //   - View-cone weighted 4-tier priority: near DL0 -> DL1 -> DL4..DL5 skyline -> DL2..DL3.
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
        ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_LOWEST);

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

        bool flushIdle = false;
        {
            std::lock_guard<std::mutex> slk(mStateMutex);
            if (mHostGenQueue.empty()) {
                flushIdle = true;
            } else {
                // Strict 4-tier priority selection: Tier 0 (DL0) -> Tier 1 (DL1) -> Tier 2 (DL4..DL5) -> Tier 3 (DL2..DL3)
                const float camX    = mCamPos[0];
                const float camZ    = mCamPos[2];
                const float fwdX    = mCamFwdXZ[0];
                const float fwdZ    = mCamFwdXZ[1];
                const float natBlks = mNativeBlocks;
                size_t bestIdx = 0u;
                SectionPriority bestPrio{ 255u, 1e30f };
                for (size_t i = 0u; i < mHostGenQueue.size(); ++i) {
                    const SectionPriority prio = ComputeSectionWaveAndScore(
                        mHostGenQueue[i], camX, camZ, fwdX, fwdZ, natBlks
                    );
                    if (PriorityLess(prio, bestPrio)) { bestPrio = prio; bestIdx = i; }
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
        }
        if (flushIdle) {
            // Release mStateMutex BEFORE taking mGenWriteMutex / running LZ4 + SQLite disk commit!
            std::lock_guard<std::mutex> wlk(mGenWriteMutex);
            FlushPendingGenWritesLocked(true);
            continue;
        }

        const auto cfg = core::SettingsManager::Instance().Snapshot();
        if (!cfg.enableHostWorldGen ||
            mIsRemoteServer.load(std::memory_order_acquire) ||
            !HasSamplerForDimension(mHostSamplerMask.load(std::memory_order_acquire), dimId)) {
            continue;
        }
        const BedrockHostApiV1* hostApi = QueryHostApi();
        LodSection sec{};
        if (!GenerateHostSectionForKey(hostApi, dimId, key, worldSeed, lowVramNow, coarseBuf, full64, sec)) {
            continue;
        }
        if (mWorldEpoch.load(std::memory_order_acquire) != startEpoch) continue;

        // Greedy mesh immediately for fast GPU upload, then enqueue batched SQLite persistence
        SectionMeshResult mesh{};
        LodMesher::BuildSectionMesh(sec, mesh, core::SettingsManager::Instance().Snapshot().enableProceduralFlora, lowVramNow);
        if (!mesh.opaqueQuads.empty() || !mesh.waterQuads.empty()) {
            ReadySectionUpload up{};
            up.key = key;
            up.quads.reserve(mesh.opaqueQuads.size() + mesh.waterQuads.size());
            up.quads.insert(up.quads.end(), mesh.opaqueQuads.begin(), mesh.opaqueQuads.end());
            up.quads.insert(up.quads.end(), mesh.waterQuads.begin(), mesh.waterQuads.end());
            std::memcpy(up.maxHeightMap, mesh.maxHeightMap, sizeof(up.maxHeightMap));
        std::memcpy(up.topColorMap, mesh.topColorMap, sizeof(up.topColorMap));

            std::lock_guard<std::mutex> slk(mStateMutex);
            if (mWorldEpoch.load(std::memory_order_acquire) == startEpoch) {
                const size_t maxReady = lowVramNow ? 96u : 320u;
                PushReadyUploadLocked(std::move(up), maxReady);
            }
        }

        // Batched SQLite WAL persistence (skip coarse DL4..DL5 since they regenerate in <0.3ms on demand, keeping cache lean!)
        if (key.detailLevel <= 3u) {
            std::lock_guard<std::mutex> wlk(mGenWriteMutex);
            if (mWorldEpoch.load(std::memory_order_acquire) == startEpoch) {
                mPendingGenDbWrites.push_back(std::move(sec));
                FlushPendingGenWritesLocked(false);
            }
        }

        // Cooperative pacing: give Mojang's integrated server & chunk builders plenty of CPU headroom during flight
        if (((++genCounter) & 1u) == 0u) {
            ::Sleep(lowVramNow ? 3u : 2u);
        }
    }
}

void LodManager::LivePatchLoop() {
    // Patches live client RAM LevelChunk snapshots (Realms + local builds/torches) directly into DL0 sections,
    // persists to dim_<id>.sqlite (superseding generated columns), cascades DL1..DL4 preserving blockLight4, and queues GPU upload.
    LodDatabase patchDb;
    std::string openWorldKey;
    int32_t     openDimId = -999;

    auto patchChunkIntoDl0Section = [](const LodSection& existing, const std::vector<CompactLiveChunk>& chunks, const SectionKey& dl0Key, LodSection& outSec) {
        outSec = {};
        outSec.key = dl0Key;
        outSec.spans.reserve(std::max<size_t>(existing.spans.size(), 4096u));

        static constexpr uint8_t kWaterTintTable[12][3] = {
            {  45u, 115u, 210u }, // 0: default / river / forest / plains
            {  76u, 101u,  89u }, // 1: swamp / mangrove_swamp
            {  40u, 152u, 196u }, // 2: warm_ocean
            {  42u, 128u, 184u }, // 3: lukewarm_ocean
            {  34u,  70u, 136u }, // 4: cold_ocean / frozen_ocean
            {  14u,  78u, 207u }, // 5: meadow
            {  93u, 183u, 239u }, // 6: cherry_grove
            { 118u, 136u, 157u }, // 7: pale_garden
            {  40u, 112u, 130u }, // 8: taiga
            {  57u,  56u, 201u }, // 9: snowy / grove / frozen peaks
            {  50u, 165u, 152u }, // 10: desert / savanna
            {  20u, 162u, 197u }, // 11: jungle / bamboo
        };

        // Map local chunk slot (0..15) -> pointer into chunks batch
        const CompactLiveChunk* liveGrid[16]{};
        for (const auto& ch : chunks) {
            const int32_t lx = ch.chunkX - dl0Key.secX * 4;
            const int32_t lz = ch.chunkZ - dl0Key.secZ * 4;
            if (lx >= 0 && lx < 4 && lz >= 0 && lz < 4) {
                liveGrid[lz * 4 + lx] = &ch;
            }
        }

        for (uint32_t sz = 0u; sz < kSectionGridDim; ++sz) {
            const uint32_t czLocal = sz >> 4u;
            const uint32_t bzLocal = sz & 15u;
            for (uint32_t sx = 0u; sx < kSectionGridDim; ++sx) {
                const uint32_t cxLocal = sx >> 4u;
                const uint32_t bxLocal = sx & 15u;
                const uint32_t secCol  = sz * kSectionGridDim + sx;
                outSec.colOffsets[secCol] = static_cast<uint32_t>(outSec.spans.size());

                const CompactLiveChunk* live = liveGrid[czLocal * 4u + cxLocal];
                if (live != nullptr) {
                    const uint32_t chCol = bzLocal * 16u + bxLocal;
                    const uint16_t beg   = live->colOffsets[chCol];
                    const uint16_t end   = live->colOffsets[chCol + 1u];
                    int32_t topY         = kWorldMinY;
                    bool    wroteAny     = false;
                    bool    sawWater     = false;

                    if (beg < end && end <= live->spans.size()) {
                        int32_t lowestNewBot = 384;
                        for (uint16_t si = beg; si < end; ++si) {
                            const BedrockLodLiveSpanV1& sp = live->spans[si];
                            const int32_t sTop = std::clamp<int32_t>(sp.yTop, kWorldMinY, 384);
                            const int32_t sBot = std::clamp<int32_t>(sp.yBottom, kWorldMinY, sTop);
                            lowestNewBot = std::min(lowestNewBot, sBot);
                            const uint32_t sH  = static_cast<uint32_t>(std::clamp(sTop - sBot + 1, 1, 1024));
                            const bool isWater = (sp.flags & BEDROCK_LOD_LIVE_COL_FLAG_WATER) != 0u;
                            if (isWater) {
                                const uint32_t wDepth = std::max<uint32_t>(1u, sp.meta7);
                                const uint8_t  wMeta  = static_cast<uint8_t>(std::min<uint32_t>(wDepth * 4u, 63u) & kSpanMetaPayloadMask);
                                const uint32_t wtIdx  = static_cast<uint32_t>(sp.reserved & 0x0Fu);
                                const uint8_t* wRgb   = kWaterTintTable[(wtIdx < 12u) ? wtIdx : 0u];
                                outSec.spans.push_back(ColumnSpan::Make(
                                    sTop, sH, 15u, 0u, static_cast<uint8_t>(kSpanFlagWater),
                                    wRgb[0], wRgb[1], wRgb[2], wMeta
                                ));
                                sawWater = true;
                            } else {
                                const uint8_t r = static_cast<uint8_t>((sp.rgb24 >> 16u) & 0xFFu);
                                const uint8_t g = static_cast<uint8_t>((sp.rgb24 >> 8u)  & 0xFFu);
                                const uint8_t b = static_cast<uint8_t>( sp.rgb24         & 0xFFu);
                                const bool isFoliage = (sp.flags & BEDROCK_LOD_LIVE_COL_FLAG_FOLIAGE) != 0u;
                                const bool isDirEmit = (sp.flags & BEDROCK_LOD_LIVE_COL_FLAG_DIRECT_EMISSIVE) != 0u;
                                const bool isCool    = (sp.flags & BEDROCK_LOD_LIVE_COL_FLAG_COOL_LIGHT) != 0u;
                                const uint8_t blkL   = static_cast<uint8_t>(sp.blockLight4 & 0x0Fu);
                                const uint8_t sFlags = static_cast<uint8_t>(
                                    kSpanFlagSolid |
                                    (isFoliage ? kSpanFlagFoliage : 0u) |
                                    (isDirEmit ? kSpanFlagEmissive : 0u)
                                );
                                const uint8_t sMeta = static_cast<uint8_t>(
                                    (sp.meta7 & kSpanMetaPayloadMask) |
                                    ((blkL > 0u && isCool) ? kSpanMetaCoolLight : 0u)
                                );
                                // Open-air floating sky builds (sBot > 64: airship hulls/gondolas) receive 360-deg lateral sky light!
                                const uint8_t skyL = sawWater ? 6u : ((si == beg) ? 15u : ((sBot > 64) ? 13u : 10u));
                                outSec.spans.push_back(ColumnSpan::Make(sTop, sH, skyL, blkL, sFlags, r, g, b, sMeta));
                            }
                            if (!wroteAny || sTop > topY) topY = sTop;
                            wroteAny = true;
                        }
                        // Bidirectional partial-subchunk merge: preserve existing ground when sky-only arrives,
                        // AND preserve existing sky builds (airships, sphere towers Y>=80) above the highest
                        // captured subchunk in live->subchunkMask! Explicit block edits bypass upper preservation.
                        if (!existing.Empty()) {
                            const uint32_t eb = existing.colOffsets[secCol];
                            const uint32_t ee = existing.colOffsets[secCol + 1u];
                            if ((live->subchunkMask & 0x0FFu) == 0u) {
                                for (uint32_t ei = eb; ei < ee; ++ei) {
                                    const ColumnSpan esp = existing.spans[ei];
                                    if (esp.YTopWorld() < lowestNewBot - 1) {
                                        outSec.spans.push_back(esp);
                                        if (!wroteAny || esp.YTopWorld() > topY) topY = esp.YTopWorld();
                                        wroteAny = true;
                                    }
                                }
                            }
                            if (!live->isBlockEdit && live->subchunkMask != 0u) {
                                int32_t maxLiveSubY = -4;
                                for (uint32_t b = 0u; b < 24u; ++b) {
                                    if ((live->subchunkMask & (1u << b)) != 0u) {
                                        maxLiveSubY = static_cast<int32_t>(b) - 4;
                                    }
                                }
                                const int32_t  liveCoveredTopY = (maxLiveSubY + 1) * 16 - 1;
                                const int32_t  keepFloorY      = std::max(liveCoveredTopY, 79);
                                const uint32_t colStart        = outSec.colOffsets[secCol];
                                const int32_t  highestNewTop   = wroteAny ? topY : kWorldMinY;
                                std::vector<ColumnSpan> upperKeep;
                                for (uint32_t ei = eb; ei < ee; ++ei) {
                                    const ColumnSpan esp = existing.spans[ei];
                                    if (esp.YBottomWorld() > keepFloorY && esp.YBottomWorld() > highestNewTop + 1) {
                                        upperKeep.push_back(esp);
                                        if (!wroteAny || esp.YTopWorld() > topY) topY = esp.YTopWorld();
                                        wroteAny = true;
                                    }
                                }
                                if (!upperKeep.empty()) {
                                    outSec.spans.insert(outSec.spans.begin() + colStart, upperKeep.begin(), upperKeep.end());
                                }
                            }
                        }
                    }
                    outSec.maxHeightMap[secCol] = wroteAny
                        ? static_cast<uint16_t>(std::clamp(topY - kWorldMinY, 0, 1023))
                        : 0u;
                    continue;
                }

                // Preserve existing columns for chunks not in this patch batch
                if (!existing.Empty()) {
                    const uint32_t eb = existing.colOffsets[secCol];
                    const uint32_t ee = existing.colOffsets[secCol + 1u];
                    outSec.maxHeightMap[secCol] = existing.maxHeightMap[secCol];
                    if (ee > eb) {
                        outSec.spans.insert(outSec.spans.end(), existing.spans.begin() + eb, existing.spans.begin() + ee);
                    }
                } else {
                    outSec.maxHeightMap[secCol] = 0u;
                }
            }
        }
        outSec.colOffsets[kSectionColumns] = static_cast<uint32_t>(outSec.spans.size());
    };

    while (mRunning.load(std::memory_order_acquire)) {
        std::vector<CompactLiveChunk> batch;
        {
            std::unique_lock<std::mutex> ulk(mLivePatchMutex);
            mLivePatchCv.wait_for(ulk, std::chrono::milliseconds(150), [&]() {
                return !mRunning.load(std::memory_order_acquire) || !mLiveSnapshotQueue.empty();
            });
            if (!mRunning.load(std::memory_order_acquire)) break;
            while (!mLiveSnapshotQueue.empty() && batch.size() < 48u) {
                batch.push_back(std::move(mLiveSnapshotQueue.front()));
                mLiveSnapshotQueue.pop_front();
            }
        }
        if (batch.empty()) continue;

        std::string worldKey;
        int32_t     dimId    = 0;
        uint32_t    curEpoch = 0u;
        {
            std::lock_guard<std::mutex> slk(mStateMutex);
            worldKey = mActiveWorld.worldKey;
            dimId    = mActiveDimId.load(std::memory_order_relaxed);
            curEpoch = mWorldEpoch.load(std::memory_order_acquire);
        }
        if (worldKey.empty() || dimId < 0) {
            // World key not yet latched (e.g. first 250ms entering Realm): re-queue briefly and wake WorldPoller
            mForceWorldPoll.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> llk(mLivePatchMutex);
                for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
                    if (mLiveSnapshotQueue.size() < 512u) mLiveSnapshotQueue.push_front(std::move(*it));
                }
            }
            ::Sleep(150u);
            continue;
        }

        if (!patchDb.IsOpen() || openWorldKey != worldKey || openDimId != dimId) {
            patchDb.Close();
            if (!patchDb.Open(core::GetLodCacheDir(), worldKey, dimId, mLowVramTier.load(std::memory_order_relaxed), false)) {
                ::Sleep(100u);
                continue;
            }
            openWorldKey = worldKey;
            openDimId    = dimId;
        }

        // Group incoming 16x16 snapshots by target DL0 section (4x4 chunks)
        std::map<std::pair<int32_t, int32_t>, std::vector<CompactLiveChunk>> groups;
        for (auto& ch : batch) {
            if (ch.dimId != dimId) continue;
            groups[{ FloorDiv4(ch.chunkX), FloorDiv4(ch.chunkZ) }].push_back(std::move(ch));
        }
        if (groups.empty()) continue;

        std::vector<LodSection> patchedBatch;
        std::vector<SectionKey> changedDl0;
        patchedBatch.reserve(groups.size());
        changedDl0.reserve(groups.size());

        for (const auto& [secCoord, chunkList] : groups) {
            if (!mRunning.load(std::memory_order_acquire) ||
                mWorldEpoch.load(std::memory_order_acquire) != curEpoch) {
                break;
            }
            const SectionKey k0{ 0u, secCoord.first, secCoord.second };
            LodSection existing{};
            patchDb.GetSection(k0, existing);
            LodSection merged{};
            patchChunkIntoDl0Section(existing, chunkList, k0, merged);
            if (!merged.Empty()) {
                ColumnBuilder::PropagateSectionBlockLight(merged);
                changedDl0.push_back(k0);
                patchedBatch.push_back(std::move(merged));
            }
        }

        if (!patchedBatch.empty() && mWorldEpoch.load(std::memory_order_acquire) == curEpoch) {
            patchDb.PutSectionsBatch(patchedBatch);
            {
                std::lock_guard<std::mutex> slk(mStateMutex);
                for (const auto& s : patchedBatch) {
                    EnqueueRealUpgradeLocked(s.key, CountEmptyColumns(s) == 0u);
                }
            }
            mWorkerCv.notify_all();
            RebuildAncestorParents(patchDb, curEpoch, changedDl0);
            mCachedSectionCount.store(static_cast<uint32_t>(patchDb.TotalSectionCount()), std::memory_order_relaxed);
        }
    }
    patchDb.Close();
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
                    {
                        std::lock_guard<std::mutex> slk(mStateMutex);
                        for (const auto& s : parentBatch) {
                            EnqueueRealUpgradeLocked(s.key, CountEmptyColumns(s) == 0u);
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
                    EnqueueRealUpgradeLocked(s.key, CountEmptyColumns(s) == 0u);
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
            {
                std::lock_guard<std::mutex> slk(mStateMutex);
                for (const auto& s : parentBatch) {
                    EnqueueRealUpgradeLocked(s.key, CountEmptyColumns(s) == 0u);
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
        size_t dirtyCount = 0u;
        {
            std::lock_guard<std::mutex> slk(mStateMutex);
            dirtyCount = mDirtyLiveDl0Sections.size();
        }
        const uint64_t incDebounceMs = (dirtyCount > 0u && dirtyCount <= 16u) ? 1500ull : 4000ull;
        const bool incDue            = mIncrementalSeedNeeded.load(std::memory_order_acquire) &&
                                       (nowMs - mLastIncrementalSeedMs.load(std::memory_order_relaxed) >= incDebounceMs);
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
        // CRITICAL: Never seed or overwrite dim_0.sqlite from an unlocked local save folder (e.g. an older
        // local backup matching a Realm/cloud world by name). Live RAM snapshots are authoritative!
        if (!world.isLocked) {
            if (epochChanged) {
                core::LogFormat(
                    "INFO",
                    "[LodManager] Skipping LevelDB background seeder for unlocked save '%s' (%s) — live RAM snapshots are authoritative.",
                    world.worldName.c_str(), world.worldKey.c_str()
                );
            }
            continue;
        }
        if (!epochChanged && dirtyOnly.empty()) continue;

        LodDatabase bgDb;
        if (!bgDb.Open(core::GetLodCacheDir(), world.worldKey, dimId, mLowVramTier.load(std::memory_order_relaxed), false)) {
            continue;
        }

        // Targeted incremental pass: inspect dirty DL0 keys (fill EMPTY columns only — NEVER overwrite live RAM columns!)
        if (!epochChanged) {
            std::vector<SectionKey> pendingDirty;
            {
                std::lock_guard<std::mutex> slk(mStateMutex);
                for (const auto& dk : dirtyOnly) {
                    if (mKnownRealSections.find(dk) == mKnownRealSections.end()) {
                        pendingDirty.push_back(dk);
                    }
                }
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
                LodSection existing{};
                bgDb.GetSection(dk, existing);
                if (!existing.Empty() && CountEmptyColumns(existing) == 0u) {
                    continue; // Already complete in SQLite; live RAM patches own updates
                }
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
                    if (existing.Empty()) {
                        writtenDl0.push_back(dk);
                        batchWrite.push_back(std::move(sec0));
                    } else {
                        LodSection merged{};
                        merged.key = dk;
                        merged.spans.reserve(existing.spans.size() + sec0.spans.size() / 2u);
                        bool filledAny = false;
                        for (uint32_t c = 0u; c < kSectionColumns; ++c) {
                            merged.colOffsets[c] = static_cast<uint32_t>(merged.spans.size());
                            const uint32_t eb = existing.colOffsets[c];
                            const uint32_t ee = existing.colOffsets[c + 1u];
                            if (ee > eb) {
                                merged.maxHeightMap[c] = existing.maxHeightMap[c];
                                merged.spans.insert(merged.spans.end(), existing.spans.begin() + eb, existing.spans.begin() + ee);
                            } else {
                                const uint32_t nb = sec0.colOffsets[c];
                                const uint32_t ne = sec0.colOffsets[c + 1u];
                                merged.maxHeightMap[c] = sec0.maxHeightMap[c];
                                if (ne > nb) {
                                    merged.spans.insert(merged.spans.end(), sec0.spans.begin() + nb, sec0.spans.begin() + ne);
                                    filledAny = true;
                                }
                            }
                        }
                        merged.colOffsets[kSectionColumns] = static_cast<uint32_t>(merged.spans.size());
                        if (filledAny && !merged.Empty()) {
                            ColumnBuilder::PropagateSectionBlockLight(merged);
                            writtenDl0.push_back(dk);
                            batchWrite.push_back(std::move(merged));
                        }
                    }
                }
                ::Sleep(1u);
            }
            if (!batchWrite.empty()) {
                bgDb.PutSectionsBatch(batchWrite);
                {
                    std::lock_guard<std::mutex> slk(mStateMutex);
                    for (const auto& s : batchWrite) {
                        EnqueueRealUpgradeLocked(s.key, CountEmptyColumns(s) == 0u);
                    }
                }
                mWorkerCv.notify_all();
                RebuildAncestorParents(bgDb, curEpoch, writtenDl0);
            }
            mCachedSectionCount.store(static_cast<uint32_t>(bgDb.TotalSectionCount()), std::memory_order_relaxed);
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
                    {
                        std::lock_guard<std::mutex> slk(mStateMutex);
                        for (const auto& s : batchWrite) {
                            EnqueueRealUpgradeLocked(s.key, CountEmptyColumns(s) == 0u);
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
            {
                std::lock_guard<std::mutex> slk(mStateMutex);
                for (const auto& s : batchWrite) {
                    EnqueueRealUpgradeLocked(s.key, CountEmptyColumns(s) == 0u);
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
        mLastIncrementalSeedMs.store(::GetTickCount64(), std::memory_order_relaxed);
        bgDb.Close();
    }
}

} // namespace bedrocklod::lod
