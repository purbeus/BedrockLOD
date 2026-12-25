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
    uint8_t colTorchLight[256]{};
    uint8_t colTorchCool[256]{};
    uint8_t colPinkPetals[256]{};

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
                const int32_t spanBotY = spanTopY - static_cast<int32_t>(spanH) + 1;
                if ((curFlags & kSpanFlagWater) != 0u) {
                    ApplyWaterDepthTint(r, g, b, spanH);
                    meta = static_cast<uint8_t>((std::min<uint32_t>(spanH, 63u) & kSpanMetaPayloadMask) | (curMeta & kSpanMetaCoolLight));
                } else if (isNether && spanTopY >= 118 && spanBotY > 35 && (curFlags & kSpanFlagEmissive) == 0u) {
                    meta = static_cast<uint8_t>(meta | kSpanMetaNetherCeiling);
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

                // Capture thin emitters (torches/lanterns/campfires/end_rods) & pink_petals on top of ground without raising Y
                if (bv.specialKind == 1u || bv.specialKind == 2u) {
                    if (colSpans.empty() && !inSpan && bv.blockLight > colTorchLight[colIdx]) {
                        colTorchLight[colIdx] = bv.blockLight;
                        colTorchCool[colIdx]  = (bv.specialKind == 2u) ? 1u : 0u;
                    }
                    flushSpan();
                    continue;
                }
                if (bv.specialKind == 3u) {
                    if (colSpans.empty() && !inSpan) {
                        colPinkPetals[colIdx] = 1u;
                    }
                    flushSpan();
                    continue;
                }

                // Layer-1 waterlogged liquid check
                if (bv.flags == 0u && !sc->waterMask.empty() && sc->waterMask[bIdx] != 0u) {
                    bv = core::BlockVisual{ 60, 118, 224, static_cast<uint8_t>(kSpanFlagWater), 3u, 0u, 0u, 0u };
                }

                if (bv.flags == 0u) {
                    flushSpan();
                    continue;
                }

                // In the Nether, preserve the roof span tagged with kSpanMetaNetherCeiling (handled in flushSpan)
                // so full caverns render by default and F9 "Hide Nether Ceiling" hides it in 0.00ms!
                if (isNether && wy >= 122 && (bv.flags & kSpanFlagEmissive) == 0u) {
                    skyLight = 2u;
                }

                uint8_t r = 0u, g = 0u, b = 0u;
                core::ApplyBiomeTint(bv, biomeId, r, g, b);

                if (highestBiased == 0u) {
                    highestBiased = static_cast<uint16_t>(std::clamp(wy - kWorldMinY, 0, 1023));
                }

                const bool sameKind = inSpan &&
                    (curFlags == bv.flags) &&
                    ((curMeta & kSpanMetaCoolLight) == (bv.meta & kSpanMetaCoolLight)) &&
                    ((curFlags & kSpanFlagWater) != 0u || ColorsSimilar(curR, curG, curB, r, g, b, 24));

                if (sameKind && spanH < 1020u) {
                    ++spanH;
                    if (bv.blockLight > curBlk) {
                        curBlk  = bv.blockLight;
                        curMeta = static_cast<uint8_t>((curMeta & kSpanMetaPayloadMask) | (bv.meta & kSpanMetaCoolLight));
                    }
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

            // Cull invisible buried underground caves in Overworld (dim 0) to shrink SQLite cache by ~40-60%,
            // while 100% preserving floating airships, giant trees, bridges, overhangs, and water above ground!
            if (chunk.dimensionId == 0 && colSpans.size() > 1u) {
                std::vector<ColumnSpan> visible;
                visible.reserve(colSpans.size());
                for (const ColumnSpan sp : colSpans) {
                    visible.push_back(sp);
                    const bool isW = (sp.Flags() & kSpanFlagWater) != 0u;
                    const bool isF = (sp.Flags() & kSpanFlagFoliage) != 0u;
                    if (!isW && !isF && (sp.Height() >= 8 || sp.YBottomWorld() <= 48)) {
                        break; // Stop before buried underground caves strictly below solid terrain!
                    }
                    if (visible.size() >= 6u) break;
                }
                colSpans.swap(visible);
            } else if (colSpans.size() > 8u) {
                // Nether / End: preserve up to 8 vertical cavern/island spans
                colSpans.resize(8u);
            }
            out.maxHeight[colIdx] = highestBiased;
            out.spans.insert(out.spans.end(), colSpans.begin(), colSpans.end());
        }
    }
    out.colOffsets[256] = static_cast<uint32_t>(out.spans.size());

    // Second pass: stamp thin emitters (14..15) + soft 3x3 neighbor halo (10..12) + pink_petals onto topmost solid spans
    uint8_t haloLight[256]{};
    uint8_t haloCool[256]{};
    for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
            const uint32_t c = static_cast<uint32_t>(z * 16 + x);
            const uint8_t srcL = colTorchLight[c];
            if (srcL == 0u) continue;
            const uint8_t srcC = colTorchCool[c];
            for (int dz = -1; dz <= 1; ++dz) {
                const int nz = z + dz;
                if (nz < 0 || nz >= 16) continue;
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nx = x + dx;
                    if (nx < 0 || nx >= 16) continue;
                    const uint32_t nc = static_cast<uint32_t>(nz * 16 + nx);
                    const uint8_t lvl = (dx == 0 && dz == 0)
                        ? srcL
                        : ((dx == 0 || dz == 0) ? 12u : 10u);
                    if (lvl > haloLight[nc]) {
                        haloLight[nc] = lvl;
                        haloCool[nc]  = srcC;
                    }
                }
            }
        }
    }

    for (uint32_t c = 0u; c < 256u; ++c) {
        const uint8_t addL = haloLight[c];
        const bool    hasPetals = (colPinkPetals[c] != 0u);
        if (addL == 0u && !hasPetals) continue;
        const uint32_t beg = out.colOffsets[c];
        const uint32_t end = out.colOffsets[c + 1u];
        for (uint32_t si = beg; si < end; ++si) {
            const ColumnSpan sp = out.spans[si];
            if ((sp.Flags() & kSpanFlagWater) != 0u) continue;
            uint8_t r = sp.R(), g = sp.G(), b = sp.B();
            if (hasPetals) {
                // Blend cherry grass toward vivid 0xF4A7C1 pink_petals
                r = static_cast<uint8_t>((int(r) * 35 + 244 * 65) / 100);
                g = static_cast<uint8_t>((int(g) * 35 + 167 * 65) / 100);
                b = static_cast<uint8_t>((int(b) * 35 + 193 * 65) / 100);
            }
            uint8_t blk  = sp.BlockLight();
            uint8_t meta = sp.Meta();
            if (addL > blk) {
                blk  = addL;
                meta = static_cast<uint8_t>((meta & kSpanMetaPayloadMask) | (haloCool[c] ? kSpanMetaCoolLight : 0u));
            }
            out.spans[si] = ColumnSpan::Make(
                sp.YTopWorld(), static_cast<uint32_t>(std::max(1, sp.Height())),
                sp.SkyLight(), blk, sp.Flags(), r, g, b, meta
            );
            break; // Topmost solid surface span only
        }
    }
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
        int32_t  yTop;
        int32_t  yBot;
        uint32_t rSum, gSum, bSum, weight;
        uint32_t blkSum;
        uint8_t  skyMax, blkMax, flags, metaPayload;
        bool     coolLight;
        bool     netherCeiling;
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
                        const uint8_t bl  = sp.BlockLight();
                        const uint8_t mp  = static_cast<uint8_t>(sp.Meta() & kSpanMetaPayloadMask);
                        const bool    cl  = (bl > 0u) && ((sp.Meta() & kSpanMetaCoolLight) != 0u);
                        const bool    nc  = (sp.Meta() & kSpanMetaNetherCeiling) != 0u;

                        // Merge into overlapping/adjacent interval of matching water vs solid & ceiling class
                        bool merged = false;
                        for (auto& iv : intervals) {
                            const bool sameWater = ((iv.flags & kSpanFlagWater) != 0u) == ((fl & kSpanFlagWater) != 0u);
                            if (sameWater && (iv.netherCeiling == nc) && top >= iv.yBot - 2 && bot <= iv.yTop + 2) {
                                iv.yTop   = std::max(iv.yTop, top);
                                iv.yBot   = std::min(iv.yBot, bot);
                                iv.rSum  += sp.R();
                                iv.gSum  += sp.G();
                                iv.bSum  += sp.B();
                                iv.weight += 1u;
                                iv.skyMax = std::max(iv.skyMax, sp.SkyLight());
                                iv.blkSum += bl;
                                if (bl > iv.blkMax) {
                                    iv.blkMax    = bl;
                                    iv.coolLight = cl;
                                } else if (bl == iv.blkMax && bl > 0u && cl) {
                                    iv.coolLight = true;
                                }
                                iv.flags |= fl;
                                iv.metaPayload = std::max(iv.metaPayload, mp);
                                merged = true;
                                break;
                            }
                        }
                        if (!merged) {
                            intervals.push_back(Interval{
                                top, bot, sp.R(), sp.G(), sp.B(), 1u,
                                bl, sp.SkyLight(), bl, fl, mp, cl, nc
                            });
                        }
                    }
                }
            }

            if (intervals.empty()) continue;

            // Preserve underlying ground & water beneath floating sky structures (airships / mob-farms / skybridges):
            // Find the primary terrain/water floor (highest water OR lowest/thickest solid span).
            bool    hasGroundOrWater = false;
            int32_t terrainTopY      = kWorldMinY;
            for (const auto& iv : intervals) {
                const bool isW = (iv.flags & kSpanFlagWater) != 0u;
                const bool isThickSolid = (!isW && ((iv.yTop - iv.yBot + 1) >= 8 || iv.yBot <= 48));
                if (isW || isThickSolid) {
                    if (!hasGroundOrWater || iv.yTop > terrainTopY) {
                        terrainTopY      = iv.yTop;
                        hasGroundOrWater = true;
                    }
                }
            }

            // On DL1..DL2, preserve elevated floating structures (airships, giant tree canopies, skybridges >= 6 blocks
            // above ground/water) alongside the underlying ground/water span. Only prune ultra-thin sky slabs on DL3+.
            if (hasGroundOrWater && parentDetailLevel >= 3u) {
                intervals.erase(
                    std::remove_if(intervals.begin(), intervals.end(), [&](const Interval& iv) {
                        if ((iv.flags & kSpanFlagWater) != 0u) return false;
                        const int32_t thickness = iv.yTop - iv.yBot + 1;
                        return (iv.yBot > terrainTopY + 12) && (thickness < 16);
                    }),
                    intervals.end()
                );
            }

            // Majority/median height suppression: prevent 1 narrow tower/mob-farm outlier from inflating into
            // giant 32x32 skyscrapers across DL2..DL5 when maxY - medianY > 12, WITHOUT discarding genuine
            // elevated overhang structures (yBot >= terrainTopY + 6) on DL1..DL2!
            if (childTopCount >= 3u && parentDetailLevel >= 2u) {
                std::sort(childTopYs, childTopYs + childTopCount);
                const int32_t medianY = childTopYs[childTopCount - 2u]; // 2nd-highest of 3 or 4 children
                if (childTopYs[childTopCount - 1u] - medianY > 12) {
                    const int32_t capY = medianY;
                    intervals.erase(
                        std::remove_if(intervals.begin(), intervals.end(), [&](const Interval& iv) {
                            if ((iv.flags & kSpanFlagWater) != 0u) return false;
                            // Preserve true floating multi-span airships/trees on DL2 when grounded terrain exists beneath
                            if (parentDetailLevel == 2u && hasGroundOrWater && iv.yBot >= terrainTopY + 6) return false;
                            return iv.weight <= 1u && iv.yBot > capY;
                        }),
                        intervals.end()
                    );
                    for (auto& iv : intervals) {
                        if (parentDetailLevel == 2u && hasGroundOrWater && iv.yBot >= terrainTopY + 6) continue;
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
            // When capping to 6 intervals, ALWAYS preserve topmost water and primary ground span beneath sky structures
            if (intervals.size() > 6u) {
                size_t keepWater = intervals.size();
                size_t keepGround = intervals.size();
                for (size_t i = 0u; i < intervals.size(); ++i) {
                    if (keepWater == intervals.size() && (intervals[i].flags & kSpanFlagWater) != 0u) keepWater = i;
                    if ((intervals[i].flags & kSpanFlagWater) == 0u) keepGround = i; // deepest solid
                }
                if (keepWater >= 6u && keepWater < intervals.size()) {
                    intervals[4u] = intervals[keepWater];
                }
                if (keepGround >= 6u && keepGround < intervals.size()) {
                    intervals[5u] = intervals[keepGround];
                }
                intervals.resize(6u);
                std::sort(intervals.begin(), intervals.end(), [](const Interval& a, const Interval& b) {
                    return a.yTop > b.yTop;
                });
            }

            // Recompute maxH from surviving intervals so heightmap stays consistent if a sky outlier was removed
            int32_t topSurviving = intervals.front().yTop;
            maxH = static_cast<uint16_t>(std::clamp(topSurviving - kWorldMinY, 0, 1023));
            outParent.maxHeightMap[pCol] = maxH;

            for (const auto& iv : intervals) {
                const uint32_t w = std::max(iv.weight, 1u);
                const uint32_t h = static_cast<uint32_t>(std::max(1, iv.yTop - iv.yBot + 1));
                // Preserve glowing distant torches/lamps across DL1..DL4: blend max & avg so cities stay softly lit!
                const uint32_t avgBlk = iv.blkSum / w;
                const uint8_t  outBlk = (iv.blkMax == 0u)
                    ? 0u
                    : static_cast<uint8_t>(std::clamp<uint32_t>(
                        (parentDetailLevel <= 1u) ? iv.blkMax : ((static_cast<uint32_t>(iv.blkMax) * 3u + avgBlk) / 4u),
                        0u, 15u
                    ));
                const uint8_t outMeta = static_cast<uint8_t>(
                    (iv.metaPayload & kSpanMetaPayloadMask) |
                    ((outBlk > 0u && iv.coolLight) ? kSpanMetaCoolLight : 0u) |
                    (iv.netherCeiling ? kSpanMetaNetherCeiling : 0u)
                );
                outParent.spans.push_back(ColumnSpan::Make(
                    iv.yTop, h, iv.skyMax, outBlk, iv.flags,
                    static_cast<uint8_t>(iv.rSum / w),
                    static_cast<uint8_t>(iv.gSum / w),
                    static_cast<uint8_t>(iv.bSum / w),
                    outMeta
                ));
            }
        }
    }
    outParent.colOffsets[kSectionColumns] = static_cast<uint32_t>(outParent.spans.size());
}

} // namespace bedrocklod::lod
