#include "lod/ColumnBuilder.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace bedrocklod::lod {
namespace {

inline bool ColorsSimilar(uint8_t r0, uint8_t g0, uint8_t b0, uint8_t r1, uint8_t g1, uint8_t b1, int tol = 18) noexcept {
    return std::abs(int(r0) - int(r1)) <= tol &&
           std::abs(int(g0) - int(g1)) <= tol &&
           std::abs(int(b0) - int(b1)) <= tol;
}

// Beer-Lambert ocean water color darkening by water depth (1..32+ blocks)
inline void ApplyWaterDepthTint(uint8_t& r, uint8_t& g, uint8_t& b, uint32_t waterDepth) noexcept {
    const float d = static_cast<float>(std::min<uint32_t>(waterDepth, 32u));
    const float attR = std::exp(-d * 0.085f);
    const float attG = std::exp(-d * 0.032f);
    const float attB = std::exp(-d * 0.015f);
    r = static_cast<uint8_t>(std::clamp(static_cast<int>(r * (0.35f + 0.65f * attR)), 8, 255));
    g = static_cast<uint8_t>(std::clamp(static_cast<int>(g * (0.40f + 0.60f * attG)), 14, 255));
    b = static_cast<uint8_t>(std::clamp(static_cast<int>(b * (0.45f + 0.55f * attB)), 28, 255));
}

} // namespace

void ColumnBuilder::BuildChunkColumns(const DecodedChunk& chunk, ChunkColumns16x16& out) {
    out.cx          = chunk.cx;
    out.cz          = chunk.cz;
    out.dimensionId = chunk.dimensionId;
    out.spans.clear();
    out.spans.reserve(1024u);
    std::memset(out.maxHeight, 0, sizeof(out.maxHeight));

    if (chunk.subChunks.empty()) {
        std::memset(out.colOffsets, 0, sizeof(out.colOffsets));
        return;
    }

    // Map subY (-4..19) -> pointer into chunk.subChunks
    constexpr int32_t kMinSubY = -4;
    constexpr int32_t kMaxSubY = 19;
    constexpr int32_t kNumSubY = kMaxSubY - kMinSubY + 1; // 24 subchunks = 384 blocks (-64..319)
    const DecodedSubChunk* subGrid[kNumSubY]{};
    int32_t minPresentSub = kMaxSubY;
    int32_t maxPresentSub = kMinSubY;
    for (const auto& sc : chunk.subChunks) {
        if (sc.subY >= kMinSubY && sc.subY <= kMaxSubY && sc.blocks.size() == 4096u && !sc.palette.empty()) {
            subGrid[sc.subY - kMinSubY] = &sc;
            minPresentSub = std::min<int32_t>(minPresentSub, sc.subY);
            maxPresentSub = std::max<int32_t>(maxPresentSub, sc.subY);
        }
    }
    if (minPresentSub > maxPresentSub) {
        std::memset(out.colOffsets, 0, sizeof(out.colOffsets));
        return;
    }

    const int32_t yMinWorld = minPresentSub * 16;
    const int32_t yMaxWorld = maxPresentSub * 16 + 15;
    const bool    isNether  = (chunk.dimensionId == 1);

    std::vector<ColumnSpan> colSpans;
    colSpans.reserve(16u);

    for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
            const uint32_t colIdx = static_cast<uint32_t>(z * 16 + x);
            out.colOffsets[colIdx] = static_cast<uint32_t>(out.spans.size());
            const uint16_t biomeId = chunk.biomes2d[colIdx];

            colSpans.clear();
            bool     inSpan   = false;
            int32_t  spanTopY = 0;
            uint32_t spanH    = 0u;
            uint8_t  curR = 0u, curG = 0u, curB = 0u, curFlags = 0u, curSky = 15u, curBlk = 0u, curMeta = 0u;
            uint8_t  skyLight = isNether ? 2u : 15u;
            uint16_t highestBiased = 0u;

            auto flushSpan = [&]() {
                if (!inSpan || spanH == 0u) return;
                uint8_t r = curR, g = curG, b = curB;
                uint8_t meta = curMeta;
                if ((curFlags & kSpanFlagWater) != 0u) {
                    ApplyWaterDepthTint(r, g, b, spanH);
                    meta = static_cast<uint8_t>(std::min<uint32_t>(spanH, 255u));
                }
                colSpans.push_back(ColumnSpan::Make(spanTopY, spanH, curSky, curBlk, curFlags, r, g, b, meta));
                inSpan = false;
                spanH  = 0u;
            };

            // Scan top-down so skylight attenuates naturally under overhangs, trees, and Nether roofs
            for (int32_t wy = yMaxWorld; wy >= yMinWorld; --wy) {
                const int32_t subIdx = (wy >> 4) - kMinSubY;
                const DecodedSubChunk* sc = (subIdx >= 0 && subIdx < kNumSubY) ? subGrid[subIdx] : nullptr;
                if (sc == nullptr) {
                    flushSpan();
                    continue;
                }
                const uint32_t ly   = static_cast<uint32_t>(wy & 15);
                const uint32_t bIdx = (static_cast<uint32_t>(x) << 8u) | (static_cast<uint32_t>(z) << 4u) | ly;
                const uint16_t pIdx = sc->blocks[bIdx];
                core::BlockVisual bv = (pIdx < sc->palette.size()) ? sc->palette[pIdx] : core::BlockVisual{};

                // Layer-1 waterlogged liquid check
                if (bv.flags == 0u && !sc->waterMask.empty() && sc->waterMask[bIdx] != 0u) {
                    bv = core::BlockVisual{ 60, 118, 224, static_cast<uint8_t>(kSpanFlagWater), 3u, 0u, 0u };
                }

                if (bv.flags == 0u) {
                    flushSpan();
                    continue;
                }

                // In the Nether, skip the solid bedrock ceiling band (>= Y=122) so cavern interiors remain visible
                if (isNether && wy >= 122 && (bv.flags & kSpanFlagEmissive) == 0u) {
                    skyLight = 2u;
                    continue;
                }

                uint8_t r = 0u, g = 0u, b = 0u;
                core::ApplyBiomeTint(bv, biomeId, r, g, b);

                if (highestBiased == 0u) {
                    highestBiased = static_cast<uint16_t>(std::clamp(wy - kWorldMinY, 0, 1023));
                }

                const bool sameKind = inSpan &&
                    (curFlags == bv.flags) &&
                    ((curFlags & kSpanFlagWater) != 0u || ColorsSimilar(curR, curG, curB, r, g, b, 24));

                if (sameKind && spanH < 1020u) {
                    ++spanH;
                    if (bv.blockLight > curBlk) curBlk = bv.blockLight;
                } else {
                    flushSpan();
                    inSpan   = true;
                    spanTopY = wy;
                    spanH    = 1u;
                    curR     = r;
                    curG     = g;
                    curB     = b;
                    curFlags = bv.flags;
                    curSky   = skyLight;
                    curBlk   = bv.blockLight;
                    curMeta  = bv.meta;
                }

                // Attenuate downward skylight after passing through opaque / foliage / water
                if ((bv.flags & kSpanFlagWater) != 0u) {
                    if (skyLight > 4u) skyLight = static_cast<uint8_t>(skyLight - 1u);
                } else if ((bv.flags & kSpanFlagFoliage) != 0u) {
                    if (skyLight > 5u) skyLight = static_cast<uint8_t>(skyLight - 2u);
                } else {
                    skyLight = isNether ? 1u : 2u;
                }
            }
            flushSpan();

            // Cap max spans per column to 8 (topmost exposed layers + caves/water seafloor) to guarantee tight memory
            if (colSpans.size() > 8u) {
                colSpans.resize(8u);
            }
            out.maxHeight[colIdx] = highestBiased;
            out.spans.insert(out.spans.end(), colSpans.begin(), colSpans.end());
        }
    }
    out.colOffsets[256] = static_cast<uint32_t>(out.spans.size());
}

void ColumnBuilder::AssembleSectionDL0(
    int32_t                        secX,
    int32_t                        secZ,
    const ChunkColumns16x16* const chunks4x4[16],
    LodSection&                    outSection
) {
    outSection.key = SectionKey{ 0u, secX, secZ };
    outSection.spans.clear();
    outSection.spans.reserve(8192u);
    std::memset(outSection.maxHeightMap, 0, sizeof(outSection.maxHeightMap));

    for (uint32_t sz = 0u; sz < kSectionGridDim; ++sz) {
        const uint32_t czLocal = sz >> 4u;
        const uint32_t bzLocal = sz & 15u;
        for (uint32_t sx = 0u; sx < kSectionGridDim; ++sx) {
            const uint32_t cxLocal = sx >> 4u;
            const uint32_t bxLocal = sx & 15u;
            const uint32_t secCol  = sz * kSectionGridDim + sx;
            outSection.colOffsets[secCol] = static_cast<uint32_t>(outSection.spans.size());

            const ChunkColumns16x16* ch = chunks4x4[czLocal * 4u + cxLocal];
            if (ch == nullptr) continue;

            const uint32_t chCol = bzLocal * 16u + bxLocal;
            const uint32_t beg   = ch->colOffsets[chCol];
            const uint32_t end   = ch->colOffsets[chCol + 1u];
            outSection.maxHeightMap[secCol] = ch->maxHeight[chCol];
            if (end > beg) {
                outSection.spans.insert(outSection.spans.end(), ch->spans.begin() + beg, ch->spans.begin() + end);
            }
        }
    }
    outSection.colOffsets[kSectionColumns] = static_cast<uint32_t>(outSection.spans.size());
}

void ColumnBuilder::Downsample2x2(
    uint8_t                 parentDetailLevel,
    int32_t                 parentSecX,
    int32_t                 parentSecZ,
    const LodSection* const children2x2[4],
    LodSection&             outParent
) {
    outParent.key = SectionKey{ parentDetailLevel, parentSecX, parentSecZ };
    outParent.spans.clear();
    outParent.spans.reserve(6144u);
    std::memset(outParent.maxHeightMap, 0, sizeof(outParent.maxHeightMap));

    struct Interval {
        int32_t yTop;
        int32_t yBot;
        uint32_t rSum, gSum, bSum, weight;
        uint8_t skyMax, blkMax, flags, meta;
    };
    std::vector<Interval> intervals;
    intervals.reserve(16u);

    for (uint32_t pz = 0u; pz < kSectionGridDim; ++pz) {
        const uint32_t qz = pz >> 5u;         // 0 or 1 quadrant
        const uint32_t cz0 = (pz & 31u) * 2u; // 0..62 inside child
        for (uint32_t px = 0u; px < kSectionGridDim; ++px) {
            const uint32_t qx = px >> 5u;
            const uint32_t cx0 = (px & 31u) * 2u;
            const uint32_t pCol = pz * kSectionGridDim + px;
            outParent.colOffsets[pCol] = static_cast<uint32_t>(outParent.spans.size());

            const LodSection* child = children2x2[qz * 2u + qx];
            if (child == nullptr || child->Empty()) continue;

            intervals.clear();
            uint16_t maxH = 0u;
            int32_t  childTopYs[4]{};
            uint32_t childTopCount = 0u;

            for (uint32_t dz = 0u; dz < 2u; ++dz) {
                for (uint32_t dx = 0u; dx < 2u; ++dx) {
                    const uint32_t cCol = (cz0 + dz) * kSectionGridDim + (cx0 + dx);
                    maxH = std::max(maxH, child->maxHeightMap[cCol]);
                    const uint32_t beg = child->colOffsets[cCol];
                    const uint32_t end = child->colOffsets[cCol + 1u];
                    if (beg < end && childTopCount < 4u) {
                        childTopYs[childTopCount++] = child->spans[beg].YTopWorld();
                    }
                    for (uint32_t si = beg; si < end; ++si) {
                        const ColumnSpan sp = child->spans[si];
                        const int32_t top = sp.YTopWorld();
                        const int32_t bot = sp.YBottomWorld();
                        const uint8_t fl  = sp.Flags();

                        // Merge into overlapping/adjacent interval of matching water vs solid class
                        bool merged = false;
                        for (auto& iv : intervals) {
                            const bool sameWater = ((iv.flags & kSpanFlagWater) != 0u) == ((fl & kSpanFlagWater) != 0u);
                            if (sameWater && top >= iv.yBot - 2 && bot <= iv.yTop + 2) {
                                iv.yTop   = std::max(iv.yTop, top);
                                iv.yBot   = std::min(iv.yBot, bot);
                                iv.rSum  += sp.R();
                                iv.gSum  += sp.G();
                                iv.bSum  += sp.B();
                                iv.weight += 1u;
                                iv.skyMax = std::max(iv.skyMax, sp.SkyLight());
                                iv.blkMax = std::max(iv.blkMax, sp.BlockLight());
                                iv.flags |= fl;
                                iv.meta   = std::max(iv.meta, sp.Meta());
                                merged = true;
                                break;
                            }
                        }
                        if (!merged) {
                            intervals.push_back(Interval{
                                top, bot, sp.R(), sp.G(), sp.B(), 1u,
                                sp.SkyLight(), sp.BlockLight(), fl, sp.Meta()
                            });
                        }
                    }
                }
            }

            if (intervals.empty()) continue;

            // Majority/median height suppression: prevent 1 narrow tower/mob-farm outlier from inflating into
            // giant 32x32 skyscrapers across DL1..DL5 when maxY - medianY > 12!
            if (childTopCount >= 3u) {
                std::sort(childTopYs, childTopYs + childTopCount);
                const int32_t medianY = childTopYs[childTopCount - 2u]; // 2nd-highest of 3 or 4 children
                if (childTopYs[childTopCount - 1u] - medianY > 12) {
                    const int32_t capY = medianY;
                    intervals.erase(
                        std::remove_if(intervals.begin(), intervals.end(), [&](const Interval& iv) {
                            return iv.weight <= 1u && iv.yBot > capY;
                        }),
                        intervals.end()
                    );
                    for (auto& iv : intervals) {
                        if (iv.yTop > capY) {
                            iv.yTop = capY;
                            if (iv.yBot > iv.yTop) iv.yBot = iv.yTop;
                        }
                    }
                    const uint16_t capBiased = static_cast<uint16_t>(std::clamp(capY - kWorldMinY, 0, 1023));
                    maxH = std::min(maxH, capBiased);
                }
            }
            if (intervals.empty()) continue;
            std::sort(intervals.begin(), intervals.end(), [](const Interval& a, const Interval& b) {
                return a.yTop > b.yTop;
            });
            if (intervals.size() > 6u) intervals.resize(6u);

            outParent.maxHeightMap[pCol] = maxH;
            for (const auto& iv : intervals) {
                const uint32_t w = std::max(iv.weight, 1u);
                const uint32_t h = static_cast<uint32_t>(std::max(1, iv.yTop - iv.yBot + 1));
                outParent.spans.push_back(ColumnSpan::Make(
                    iv.yTop, h, iv.skyMax, iv.blkMax, iv.flags,
                    static_cast<uint8_t>(iv.rSum / w),
                    static_cast<uint8_t>(iv.gSum / w),
                    static_cast<uint8_t>(iv.bSum / w),
                    iv.meta
                ));
            }
        }
    }
    outParent.colOffsets[kSectionColumns] = static_cast<uint32_t>(outParent.spans.size());
}

} // namespace bedrocklod::lod
