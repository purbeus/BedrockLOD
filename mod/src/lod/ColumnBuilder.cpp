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
    int32_t seaLevel = 64, ceilingY = 127;
    bool    hasCeiling = false;
    core::GetDimensionSeaAndCeiling(chunk.dimensionId, seaLevel, ceilingY, hasCeiling);
    const bool    isNether  = (chunk.dimensionId == 1) || hasCeiling;
    const int32_t ceilSpanMinY = std::max(ceilingY - 9, seaLevel + 8);
    const int32_t ceilSkyDarkY = std::max(ceilingY - 5, seaLevel + 12);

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
            uint8_t  pendingEmitLight = 0u;
            uint8_t  pendingEmitCool  = 0u;
            int32_t  pendingEmitY     = -1000;

            auto flushSpan = [&]() {
                if (!inSpan || spanH == 0u) return;
                uint8_t r = curR, g = curG, b = curB;
                uint8_t meta = curMeta;
                const int32_t spanBotY = spanTopY - static_cast<int32_t>(spanH) + 1;
                if ((curFlags & kSpanFlagWater) != 0u) {
                    // Unified water Beer-Lambert absorption lives strictly in lod_terrain.hlsl (pass pure biome water RGB + depth!)
                    meta = static_cast<uint8_t>((std::min<uint32_t>(spanH * 4u, 63u) & kSpanMetaPayloadMask) | (curMeta & kSpanMetaCoolLight));
                } else if (isNether && spanTopY >= ceilSpanMinY && spanBotY > (seaLevel + 3) && (curFlags & kSpanFlagEmissive) == 0u) {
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

                // Capture thin emitters (torches/lanterns/campfires/end_rods) BOTH under open sky AND under overhangs/roofs!
                if (bv.specialKind == 1u || bv.specialKind == 2u) {
                    if (colSpans.empty() && !inSpan && bv.blockLight > colTorchLight[colIdx]) {
                        colTorchLight[colIdx] = bv.blockLight;
                        colTorchCool[colIdx]  = (bv.specialKind == 2u) ? 1u : 0u;
                    }
                    if (bv.blockLight >= pendingEmitLight) {
                        pendingEmitLight = bv.blockLight;
                        pendingEmitCool  = (bv.specialKind == 2u) ? 1u : 0u;
                        pendingEmitY     = wy;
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

                // Stamp pending overhang/porch/Nether thin emitter onto the immediately supporting solid block below
                if (pendingEmitLight > 0u && (bv.flags & kSpanFlagWater) == 0u) {
                    if (wy >= pendingEmitY - 2 && pendingEmitLight > bv.blockLight) {
                        bv.blockLight = pendingEmitLight;
                        bv.meta = static_cast<uint8_t>((bv.meta & kSpanMetaPayloadMask) | (pendingEmitCool ? kSpanMetaCoolLight : 0u));
                    }
                    pendingEmitLight = 0u;
                }

                // In the Nether, preserve the roof span tagged with kSpanMetaNetherCeiling (handled in flushSpan)
                // so full caverns render by default and F9 "Hide Nether Ceiling" hides it in 0.00ms!
                if (isNether && wy >= ceilSkyDarkY && (bv.flags & kSpanFlagEmissive) == 0u) {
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

            // Cull invisible buried underground caves & mountain strata in Overworld (dim 0) AND enforce Grounded Foundation Invariant:
            // 1) Absorb enclosed interior water sandwiched between touching solids strictly above sea level (Y > 64)
            //    so internal waterlogged slabs/farms inside airship hulls don't shatter the hull into 10 spans.
            // 2) For any contiguous solid mass reaching yBottom <= 64, keep at most 2 top surface strata and anchor
            //    the remainder to kWorldMinY (-64) — cuts mountain quad bloat 3-4x while preserving floating sky builds!
            // 3) If still > 8 spans, merge touching interior spans iteratively (NEVER blindly drop lower hull/gondola/ground!).
            auto isWSp = [](const ColumnSpan& s) noexcept { return (s.Flags() & kSpanFlagWater) != 0u; };
            auto isFSp = [](const ColumnSpan& s) noexcept { return (s.Flags() & kSpanFlagFoliage) != 0u; };
            if (chunk.dimensionId == 0 && !colSpans.empty()) {
                for (size_t si = 1u; si + 1u < colSpans.size(); ) {
                    if (isWSp(colSpans[si]) && colSpans[si].YTopWorld() > seaLevel &&
                        !isWSp(colSpans[si - 1u]) && !isWSp(colSpans[si + 1u]) &&
                        colSpans[si - 1u].YBottomWorld() == colSpans[si].YTopWorld() + 1 &&
                        colSpans[si].YBottomWorld() == colSpans[si + 1u].YTopWorld() + 1) {
                        const ColumnSpan prev = colSpans[si - 1u];
                        const uint32_t newH = static_cast<uint32_t>(std::clamp(prev.YTopWorld() - colSpans[si].YBottomWorld() + 1, 1, 1023));
                        colSpans[si - 1u] = ColumnSpan::Make(
                            prev.YTopWorld(), newH, prev.SkyLight(), prev.BlockLight(), prev.Flags(),
                            prev.R(), prev.G(), prev.B(), prev.Meta()
                        );
                        colSpans.erase(colSpans.begin() + static_cast<ptrdiff_t>(si));
                    } else {
                        ++si;
                    }
                }
                size_t foundationIdx = colSpans.size();
                for (size_t si = 0u; si < colSpans.size(); ++si) {
                    if (!isWSp(colSpans[si]) && !isFSp(colSpans[si]) && colSpans[si].YBottomWorld() <= seaLevel) {
                        foundationIdx = si;
                        break;
                    }
                }
                if (foundationIdx < colSpans.size()) {
                    size_t massStart = foundationIdx;
                    while (massStart > 0u) {
                        const ColumnSpan prev = colSpans[massStart - 1u];
                        if (isWSp(prev) || isFSp(prev)) break;
                        if (prev.YBottomWorld() != colSpans[massStart].YTopWorld() + 1) break;
                        --massStart;
                    }
                    const size_t anchorIdx = std::min<size_t>(foundationIdx, massStart + 1u);
                    const ColumnSpan anc = colSpans[anchorIdx];
                    const uint32_t anchoredH = static_cast<uint32_t>(std::clamp(anc.YTopWorld() - kWorldMinY + 1, 1, 1023));
                    colSpans[anchorIdx] = ColumnSpan::Make(
                        anc.YTopWorld(), anchoredH, anc.SkyLight(), anc.BlockLight(), anc.Flags(),
                        anc.R(), anc.G(), anc.B(), anc.Meta()
                    );
                    colSpans.resize(anchorIdx + 1u);
                }
            }
            // Shell-preserving compression to <= 8 spans (merges touching interior spans first, never chops off gondola/ground!)
            while (colSpans.size() > 8u) {
                size_t  bestIdx   = colSpans.size();
                int32_t bestScore = 0x7FFFFFFF;
                for (size_t i = 0u; i + 1u < colSpans.size(); ++i) {
                    const ColumnSpan a = colSpans[i];
                    const ColumnSpan b = colSpans[i + 1u];
                    if (a.YBottomWorld() != b.YTopWorld() + 1) continue;
                    const bool wA = isWSp(a), wB = isWSp(b);
                    if (wA != wB && (wA ? a.YTopWorld() : b.YTopWorld()) <= seaLevel) continue;
                    const bool topOfShell = (i == 0u) || (colSpans[i - 1u].YBottomWorld() > a.YTopWorld() + 1);
                    const bool botOfFloat = (b.YBottomWorld() > kWorldMinY + 8) &&
                                            ((i + 2u >= colSpans.size()) || (b.YBottomWorld() > colSpans[i + 2u].YTopWorld() + 1));
                    int32_t score = std::abs(int(a.R()) - int(b.R())) +
                                    std::abs(int(a.G()) - int(b.G())) +
                                    std::abs(int(a.B()) - int(b.B()));
                    if (wA != wB) score += 260;
                    if (topOfShell) score += 180;
                    if (botOfFloat) score += 160;
                    if (((a.Flags() | b.Flags()) & kSpanFlagEmissive) != 0u) score += 320;
                    if (score < bestScore) { bestScore = score; bestIdx = i; }
                }
                if (bestIdx < colSpans.size()) {
                    const ColumnSpan a = colSpans[bestIdx];
                    const ColumnSpan b = colSpans[bestIdx + 1u];
                    const bool wA = isWSp(a), wB = isWSp(b);
                    const bool topOfShell = (bestIdx == 0u) || (colSpans[bestIdx - 1u].YBottomWorld() > a.YTopWorld() + 1);
                    const bool botOfFloat = (b.YBottomWorld() > kWorldMinY + 8) &&
                                            ((bestIdx + 2u >= colSpans.size()) || (b.YBottomWorld() > colSpans[bestIdx + 2u].YTopWorld() + 1));
                    const bool pickB = (wA && !wB) || (!wA && !wB && ((!topOfShell && botOfFloat) || (!topOfShell && !botOfFloat && b.Height() > a.Height())));
                    const ColumnSpan keep = pickB ? b : a;
                    const uint32_t mergedH = static_cast<uint32_t>(std::clamp(a.YTopWorld() - b.YBottomWorld() + 1, 1, 1023));
                    const bool bothEmit = ((a.Flags() & b.Flags() & kSpanFlagEmissive) != 0u);
                    const uint8_t mergedFlags = (mergedH > 6u && !bothEmit)
                        ? static_cast<uint8_t>(keep.Flags() & ~kSpanFlagEmissive)
                        : keep.Flags();
                    colSpans[bestIdx] = ColumnSpan::Make(
                        a.YTopWorld(), mergedH, std::max(a.SkyLight(), b.SkyLight()),
                        std::max(a.BlockLight(), b.BlockLight()), mergedFlags,
                        keep.R(), keep.G(), keep.B(), keep.Meta()
                    );
                    colSpans.erase(colSpans.begin() + static_cast<ptrdiff_t>(bestIdx + 1u));
                    continue;
                }
                // Bridge smallest <= 3-block interior air gap before dropping any interior sliver
                size_t bestGapIdx = colSpans.size();
                int32_t bestGap = 0x7FFFFFFF;
                for (size_t i = 0u; i + 1u < colSpans.size(); ++i) {
                    if (isWSp(colSpans[i]) || isWSp(colSpans[i + 1u])) continue;
                    const int32_t gap = colSpans[i].YBottomWorld() - colSpans[i + 1u].YTopWorld() - 1;
                    if (gap >= 1 && gap <= 3 && gap < bestGap) { bestGap = gap; bestGapIdx = i; }
                }
                if (bestGapIdx < colSpans.size()) {
                    const ColumnSpan a = colSpans[bestGapIdx];
                    const ColumnSpan b = colSpans[bestGapIdx + 1u];
                    const uint32_t mergedH = static_cast<uint32_t>(std::clamp(a.YTopWorld() - b.YBottomWorld() + 1, 1, 1023));
                    const bool bothEmitG = ((a.Flags() & b.Flags() & kSpanFlagEmissive) != 0u);
                    const uint8_t gapFlags = (mergedH > 6u && !bothEmitG)
                        ? static_cast<uint8_t>(a.Flags() & ~kSpanFlagEmissive)
                        : a.Flags();
                    colSpans[bestGapIdx] = ColumnSpan::Make(
                        a.YTopWorld(), mergedH, std::max(a.SkyLight(), b.SkyLight()),
                        std::max(a.BlockLight(), b.BlockLight()), gapFlags,
                        a.R(), a.G(), a.B(), a.Meta()
                    );
                    colSpans.erase(colSpans.begin() + static_cast<ptrdiff_t>(bestGapIdx + 1u));
                    continue;
                }
                // Drop thinnest interior span strictly between topmost sky span and bottommost foundation
                size_t dropIdx = colSpans.size() - 1u;
                int32_t dropH = 0x7FFFFFFF;
                for (size_t i = 1u; i + 1u < colSpans.size(); ++i) {
                    if (isWSp(colSpans[i]) && colSpans[i].YTopWorld() <= seaLevel) continue;
                    const int32_t h = colSpans[i].Height() + (((colSpans[i].Flags() & kSpanFlagEmissive) != 0u) ? 64 : 0);
                    if (h < dropH) { dropH = h; dropIdx = i; }
                }
                colSpans.erase(colSpans.begin() + static_cast<ptrdiff_t>(dropIdx));
            }
            out.maxHeight[colIdx] = highestBiased;
            out.spans.insert(out.spans.end(), colSpans.begin(), colSpans.end());
        }
    }
    out.colOffsets[256] = static_cast<uint32_t>(out.spans.size());

    // Second pass: stamp thin emitters (14..15) onto exact supporting column (3x3 halo bandaid pruned; BFS owns spread!)
    uint8_t haloLight[256]{};
    uint8_t haloCool[256]{};
    for (uint32_t c = 0u; c < 256u; ++c) {
        if (colTorchLight[c] > 0u) {
            haloLight[c] = colTorchLight[c];
            haloCool[c]  = colTorchCool[c];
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
    PropagateSectionBlockLight(outSection);
}

void ColumnBuilder::PropagateSectionBlockLight(LodSection& sec) noexcept {
    if (sec.Empty() || sec.key.detailLevel != 0u) return;

    struct LightNode {
        uint8_t x;
        uint8_t z;
        uint8_t light;
        uint8_t cool;
        int16_t y;
    };

    // Stack-only bounded 2.5D BFS (0 heap allocs, < 0.08 ms): spreads emitter blockLight4 up to 6 blocks
    // horizontally (-2/step) and <= 4 blocks vertically (-1/step) onto neighboring ground & vertical walls!
    constexpr uint32_t kQueueCap  = 4096u;
    constexpr uint32_t kQueueMask = kQueueCap - 1u;
    LightNode queue[kQueueCap]{};
    uint8_t   colBestLight[kSectionColumns]{};
    uint32_t  qHead = 0u;
    uint32_t  qTail = 0u;

    for (uint32_t z = 0u; z < kSectionGridDim; ++z) {
        for (uint32_t x = 0u; x < kSectionGridDim; ++x) {
            const uint32_t col = z * kSectionGridDim + x;
            const uint32_t beg = sec.colOffsets[col];
            const uint32_t end = sec.colOffsets[col + 1u];
            for (uint32_t si = beg; si < end; ++si) {
                const ColumnSpan sp = sec.spans[si];
                const uint8_t blk = sp.BlockLight();
                if (blk < 12u) continue;
                if (blk > colBestLight[col]) {
                    colBestLight[col] = blk;
                    if (((qTail + 1u) & kQueueMask) != qHead) {
                        queue[qTail] = LightNode{
                            static_cast<uint8_t>(x), static_cast<uint8_t>(z), blk,
                            static_cast<uint8_t>((sp.Meta() & kSpanMetaCoolLight) != 0u ? 1u : 0u),
                            static_cast<int16_t>(std::clamp(sp.YTopWorld(), -64, 384))
                        };
                        qTail = (qTail + 1u) & kQueueMask;
                    }
                }
            }
        }
    }
    if (qHead == qTail) return;

    static constexpr int kDx[4] = { 1, -1, 0, 0 };
    static constexpr int kDz[4] = { 0, 0, 1, -1 };

    while (qHead != qTail) {
        const LightNode cur = queue[qHead];
        qHead = (qHead + 1u) & kQueueMask;
        if (cur.light <= 4u) continue;

        for (int d = 0; d < 4; ++d) {
            const int nx = static_cast<int>(cur.x) + kDx[d];
            const int nz = static_cast<int>(cur.z) + kDz[d];
            if (nx < 0 || nx >= static_cast<int>(kSectionGridDim) ||
                nz < 0 || nz >= static_cast<int>(kSectionGridDim)) {
                continue;
            }
            const uint32_t nCol = static_cast<uint32_t>(nz) * kSectionGridDim + static_cast<uint32_t>(nx);
            const uint32_t nb   = sec.colOffsets[nCol];
            const uint32_t ne   = sec.colOffsets[nCol + 1u];
            if (nb >= ne) continue;

            uint8_t bestPropagated = 0u;
            int16_t bestY = cur.y;
            for (uint32_t si = nb; si < ne; ++si) {
                const ColumnSpan sp = sec.spans[si];
                if ((sp.Flags() & (kSpanFlagWater | kSpanFlagFoliage)) != 0u) continue;
                const int32_t yTop = sp.YTopWorld();
                const int32_t dy   = std::abs(static_cast<int32_t>(cur.y) - yTop);
                if (dy > 4) continue;

                const uint8_t cost = static_cast<uint8_t>(3u + ((dy > 1) ? 1u : 0u));
                if (cur.light <= cost + 2u) continue;
                const uint8_t nextL = static_cast<uint8_t>(cur.light - cost);
                if (nextL > sp.BlockLight()) {
                    const uint8_t newMeta = static_cast<uint8_t>(
                        (sp.Meta() & ~kSpanMetaCoolLight) |
                        (cur.cool ? kSpanMetaCoolLight : 0u)
                    );
                    sec.spans[si] = ColumnSpan::Make(
                        yTop, static_cast<uint32_t>(std::max(1, sp.Height())),
                        sp.SkyLight(), nextL, sp.Flags(), sp.R(), sp.G(), sp.B(), newMeta
                    );
                }
                if (nextL > bestPropagated) {
                    bestPropagated = nextL;
                    bestY = static_cast<int16_t>(std::clamp(yTop, -64, 384));
                }
            }
            if (bestPropagated > colBestLight[nCol] && bestPropagated > 4u) {
                colBestLight[nCol] = bestPropagated;
                if (((qTail + 1u) & kQueueMask) != qHead) {
                    queue[qTail] = LightNode{
                        static_cast<uint8_t>(nx), static_cast<uint8_t>(nz),
                        bestPropagated, cur.cool, bestY
                    };
                    qTail = (qTail + 1u) & kQueueMask;
                }
            }
        }
    }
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

    struct ChildSpan {
        int32_t yTop;
        int32_t yBot;
        uint8_t r, g, b;
        uint8_t sky, blk, flags, metaPayload, childIdx;
        bool    isWater, isDirectEmit, coolLight, netherCeiling;
    };

    struct Cluster {
        int32_t  minYBot = 384;
        int32_t  maxYTop = kWorldMinY;
        int32_t  childTop[4]{};
        uint8_t  childMask = 0u;
        uint8_t  childCount = 0u;
        uint8_t  directEmitMask = 0u;
        uint8_t  directEmitCount = 0u;
        uint8_t  childMaxBlk[4]{};
        uint64_t rLinSum = 0ull, gLinSum = 0ull, bLinSum = 0ull;
        uint32_t colorWeight = 0u;
        uint32_t metaSum = 0u;
        uint32_t grassMetaVotes = 0u;
        uint8_t  skyMax = 0u;
        uint8_t  flags = 0u;
        uint8_t  metaPayload = 0u;
        bool     isWater = false;
        bool     isGrounded = false;
        bool     allFoliage = true;
        bool     coolLight = false;
        bool     netherCeiling = false;
        bool     keep = false;
        int32_t  outYTop = kWorldMinY;
        int32_t  outYBot = kWorldMinY;
    };

    const int32_t minSeparateGap = std::max<int32_t>(3, 1 << std::min<uint8_t>(parentDetailLevel, 4u));
    (void)minSeparateGap;

    for (uint32_t pz = 0u; pz < kSectionGridDim; ++pz) {
        const uint32_t qz  = pz >> 5u;
        const uint32_t cz0 = (pz & 31u) * 2u;
        for (uint32_t px = 0u; px < kSectionGridDim; ++px) {
            const uint32_t qx   = px >> 5u;
            const uint32_t cx0  = (px & 31u) * 2u;
            const uint32_t pCol = pz * kSectionGridDim + px;
            outParent.colOffsets[pCol] = static_cast<uint32_t>(outParent.spans.size());

            const LodSection* child = children2x2[qz * 2u + qx];
            if (child == nullptr || child->Empty()) continue;

            // 1. Gather all spans from the 2x2 child columns into stack-only arrays (0 heap allocs!)
            ChildSpan solidRaw[32]{};
            uint32_t  solidRawCnt = 0u;
            ChildSpan waterRaw[8]{};
            uint32_t  waterRawCnt = 0u;
            uint32_t  populatedChildCols = 0u;

            for (uint32_t dz = 0u; dz < 2u; ++dz) {
                for (uint32_t dx = 0u; dx < 2u; ++dx) {
                    const uint8_t  cIdx = static_cast<uint8_t>(dz * 2u + dx);
                    const uint32_t cCol = (cz0 + dz) * kSectionGridDim + (cx0 + dx);
                    const uint32_t beg  = child->colOffsets[cCol];
                    const uint32_t end  = child->colOffsets[cCol + 1u];
                    if (beg < end) ++populatedChildCols;
                    for (uint32_t si = beg; si < end; ++si) {
                        const ColumnSpan sp = child->spans[si];
                        const uint8_t fl    = sp.Flags();
                        const bool    isW   = (fl & kSpanFlagWater) != 0u;
                        ChildSpan cs{};
                        cs.yTop          = sp.YTopWorld();
                        cs.yBot          = sp.YBottomWorld();
                        cs.r             = sp.R();
                        cs.g             = sp.G();
                        cs.b             = sp.B();
                        cs.sky           = sp.SkyLight();
                        cs.blk           = sp.BlockLight();
                        cs.flags         = static_cast<uint8_t>(fl & ~kSpanFlagEmissive);
                        cs.metaPayload   = static_cast<uint8_t>(sp.Meta() & kSpanMetaPayloadMask);
                        cs.childIdx      = cIdx;
                        cs.isWater       = isW;
                        cs.isDirectEmit  = (fl & kSpanFlagEmissive) != 0u;
                        cs.coolLight     = (cs.blk > 0u) && ((sp.Meta() & kSpanMetaCoolLight) != 0u);
                        cs.netherCeiling = (sp.Meta() & kSpanMetaNetherCeiling) != 0u;
                        if (isW) {
                            if (waterRawCnt < 8u) waterRaw[waterRawCnt++] = cs;
                        } else {
                            if (solidRawCnt < 32u) solidRaw[solidRawCnt++] = cs;
                        }
                    }
                }
            }
            if (solidRawCnt == 0u && waterRawCnt == 0u) continue;
            // Suppress 1-column slivers at partial Realms chunk boundaries from bloating into coarse DL1+ monoliths
            if (parentDetailLevel >= 1u && populatedChildCols < 2u) continue;

            // 2. Vertical Interval Clustering (stack-only): sort top-down and merge ONLY if intervals
            //    overlap or sit within <= 2 blocks (preserving real air gaps under airships & canopies!).
            auto addSpanToCluster = [](Cluster& cl, const ChildSpan& cs) noexcept {
                cl.minYBot = std::min(cl.minYBot, cs.yBot);
                cl.maxYTop = std::max(cl.maxYTop, cs.yTop);
                const uint8_t bit = static_cast<uint8_t>(1u << cs.childIdx);
                if ((cl.childMask & bit) == 0u) {
                    cl.childMask |= bit;
                    cl.childTop[cs.childIdx] = cs.yTop;
                    ++cl.childCount;
                } else {
                    cl.childTop[cs.childIdx] = std::max(cl.childTop[cs.childIdx], cs.yTop);
                }
                if (cs.isDirectEmit && (cl.directEmitMask & bit) == 0u) {
                    cl.directEmitMask |= bit;
                    ++cl.directEmitCount;
                }
                if (cs.blk > cl.childMaxBlk[cs.childIdx]) {
                    cl.childMaxBlk[cs.childIdx] = cs.blk;
                    if (cs.coolLight) cl.coolLight = true;
                }
                cl.rLinSum += static_cast<uint64_t>(cs.r) * static_cast<uint64_t>(cs.r);
                cl.gLinSum += static_cast<uint64_t>(cs.g) * static_cast<uint64_t>(cs.g);
                cl.bLinSum += static_cast<uint64_t>(cs.b) * static_cast<uint64_t>(cs.b);
                ++cl.colorWeight;
                cl.metaSum    += cs.metaPayload;
                if (!cs.isWater && (cs.metaPayload == 1u || cs.metaPayload == 2u)) {
                    ++cl.grassMetaVotes;
                }
                cl.skyMax      = std::max(cl.skyMax, cs.sky);
                cl.flags      |= cs.flags;
                cl.metaPayload = std::max(cl.metaPayload, cs.metaPayload);
                cl.isWater     = cs.isWater;
                cl.netherCeiling = cs.netherCeiling;
                if (!cs.isWater && cs.yBot <= kWorldMinY + 8) cl.isGrounded = true;
                if ((cs.flags & kSpanFlagFoliage) == 0u) cl.allFoliage = false;
            };

            std::sort(solidRaw, solidRaw + solidRawCnt, [](const ChildSpan& a, const ChildSpan& b) noexcept {
                return a.yTop > b.yTop;
            });

            Cluster clusters[16]{};
            uint32_t clusterCnt = 0u;

            for (uint32_t i = 0u; i < solidRawCnt; ++i) {
                const ChildSpan& cs = solidRaw[i];
                bool merged = false;
                for (uint32_t ci = 0u; ci < clusterCnt; ++ci) {
                    Cluster& cl = clusters[ci];
                    if (cl.isWater || cl.netherCeiling != cs.netherCeiling) continue;
                    // Never merge a floating span into a grounded span if there is a real air gap (>= 3 blocks)
                    if (cs.yTop >= cl.minYBot - 2 && cs.yBot <= cl.maxYTop + 2) {
                        addSpanToCluster(cl, cs);
                        merged = true;
                        break;
                    }
                }
                if (!merged && clusterCnt < 14u) {
                    Cluster nc{};
                    addSpanToCluster(nc, cs);
                    clusters[clusterCnt++] = nc;
                }
            }

            // Cluster water spans separately
            for (uint32_t i = 0u; i < waterRawCnt; ++i) {
                const ChildSpan& cs = waterRaw[i];
                bool merged = false;
                for (uint32_t ci = 0u; ci < clusterCnt; ++ci) {
                    Cluster& cl = clusters[ci];
                    if (!cl.isWater) continue;
                    if (cs.yTop >= cl.minYBot - 2 && cs.yBot <= cl.maxYTop + 2) {
                        addSpanToCluster(cl, cs);
                        merged = true;
                        break;
                    }
                }
                if (!merged && clusterCnt < 16u) {
                    Cluster nc{};
                    addSpanToCluster(nc, cs);
                    clusters[clusterCnt++] = nc;
                }
            }

            // 3. Per-Cluster Filtering Rules (Grounded Foundation vs Floating Structure + Trunk Continuity)
            int32_t terrainTop = kWorldMinY;
            int32_t lowestCanopyBot = 384;
            bool    hasOverhangingCanopy = false;
            for (uint32_t ci = 0u; ci < clusterCnt; ++ci) {
                const Cluster& cl = clusters[ci];
                if (cl.isGrounded && !cl.netherCeiling) {
                    terrainTop = std::max(terrainTop, cl.maxYTop);
                } else if (cl.isWater) {
                    terrainTop = std::max(terrainTop, cl.maxYTop);
                } else if (!cl.isGrounded && cl.allFoliage && cl.childCount >= 2u) {
                    hasOverhangingCanopy = true;
                    lowestCanopyBot = std::min(lowestCanopyBot, cl.minYBot);
                }
            }

            uint32_t keptCnt = 0u;
            for (uint32_t ci = 0u; ci < clusterCnt; ++ci) {
                Cluster& cl = clusters[ci];
                if (cl.isWater) {
                    cl.keep    = true;
                    cl.outYTop = cl.maxYTop;
                    cl.outYBot = cl.minYBot;
                    ++keptCnt;
                } else if (cl.isGrounded) {
                    // Grounded foundation: anchor yBottom = -64 & compute trimmed mean yTop (kills narrow monolith spikes!)
                    int32_t tops[4]{};
                    uint32_t nT = 0u;
                    for (uint32_t b = 0u; b < 4u; ++b) {
                        if ((cl.childMask & (1u << b)) != 0u) tops[nT++] = cl.childTop[b];
                    }
                    std::sort(tops, tops + nT);
                    int32_t sumY = 0;
                    uint32_t useN = nT;
                    if (nT >= 3u && (tops[nT - 1u] - tops[nT - 2u]) > 12) {
                        useN = nT - 1u; // Drop extreme single-column +12 spike outlier
                    }
                    for (uint32_t k = 0u; k < useN; ++k) sumY += tops[k];
                    cl.outYTop = (useN > 0u) ? (sumY / static_cast<int32_t>(useN)) : cl.maxYTop;
                    cl.outYBot = kWorldMinY;
                    cl.keep    = true;
                    ++keptCnt;
                } else {
                    const int32_t clHeight = cl.maxYTop - cl.minYBot + 1;
                    // Filter out tiny isolated 1-block floating leaf/bush specks above ground
                    const bool isFloatingSpeck = cl.allFoliage && (cl.childCount <= 1u) && (clHeight <= 2) && (cl.minYBot > terrainTop + 2);
                    // Preserve contiguous giant-tree trunks through DL1..DL2 so tall trees never break into floating blocks
                    const bool isTrunkBridge = (parentDetailLevel <= 2u) && !cl.allFoliage &&
                                               (cl.minYBot <= terrainTop + 4) &&
                                               ((hasOverhangingCanopy && cl.maxYTop >= lowestCanopyBot - 2) ||
                                                (clHeight >= 3 && cl.maxYTop >= terrainTop + 5));
                    const bool isBoldFloating = !cl.allFoliage && (clHeight >= 4) && (cl.minYBot >= terrainTop + 6) && (parentDetailLevel <= 3u);
                    if (!isFloatingSpeck && (cl.childCount >= 2u || isBoldFloating || isTrunkBridge || cl.netherCeiling)) {
                        cl.outYTop = cl.maxYTop;
                        cl.outYBot = cl.minYBot;
                        cl.keep    = true;
                        ++keptCnt;
                    }
                }
            }
            if (keptCnt == 0u) continue;

            // Compact surviving clusters and sort top-down by outYTop descending
            Cluster kept[16]{};
            uint32_t kOut = 0u;
            for (uint32_t ci = 0u; ci < clusterCnt; ++ci) {
                if (clusters[ci].keep) kept[kOut++] = clusters[ci];
            }
            std::sort(kept, kept + kOut, [](const Cluster& a, const Cluster& b) noexcept {
                return a.outYTop > b.outYTop;
            });

            if (kOut > 8u) {
                uint32_t keepWater = kOut, keepGround = kOut;
                for (uint32_t i = 0u; i < kOut; ++i) {
                    if (keepWater == kOut && kept[i].isWater) keepWater = i;
                    if (kept[i].isGrounded) keepGround = i;
                }
                if (keepWater >= 8u && keepWater < kOut) kept[6u] = kept[keepWater];
                if (keepGround >= 8u && keepGround < kOut) kept[7u] = kept[keepGround];
                kOut = 8u;
                std::sort(kept, kept + kOut, [](const Cluster& a, const Cluster& b) noexcept {
                    return a.outYTop > b.outYTop;
                });
            }

            // Recompute maxHeightMap from surviving clusters (ignoring Nether ceiling)
            int32_t topSurviving = kept[0].outYTop;
            for (uint32_t i = 0u; i < kOut; ++i) {
                if (!kept[i].netherCeiling) { topSurviving = kept[i].outYTop; break; }
            }
            outParent.maxHeightMap[pCol] = static_cast<uint16_t>(std::clamp(topSurviving - kWorldMinY, 0, 1023));

            // 4. Emit energy-conserving mipmapped spans (linear RGB avg + area-averaged blockLight / 4!)
            for (uint32_t i = 0u; i < kOut; ++i) {
                const Cluster& cl = kept[i];
                const uint32_t w  = std::max(cl.colorWeight, 1u);
                const uint8_t  outR = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(std::sqrt(static_cast<double>(cl.rLinSum) / static_cast<double>(w)))), 0, 255));
                const uint8_t  outG = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(std::sqrt(static_cast<double>(cl.gLinSum) / static_cast<double>(w)))), 0, 255));
                const uint8_t  outB = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(std::sqrt(static_cast<double>(cl.bLinSum) / static_cast<double>(w)))), 0, 255));

                // Energy-conserving area-averaged blockLight across all 4 child columns (missing children contribute 0)
                const uint32_t blkSum = static_cast<uint32_t>(cl.childMaxBlk[0]) +
                                        static_cast<uint32_t>(cl.childMaxBlk[1]) +
                                        static_cast<uint32_t>(cl.childMaxBlk[2]) +
                                        static_cast<uint32_t>(cl.childMaxBlk[3]);
                const uint8_t avgBlk = static_cast<uint8_t>(std::min<uint32_t>(blkSum / 4u, 15u));

                // Preserve directEmissive ONLY when >= 2 children on DL1 or >= 3 children on DL2+ are direct emitters
                // AND the resulting span is a genuine thin/lava emitter (never a 100-block grounded stone mountain!)
                const uint32_t outH = static_cast<uint32_t>(std::clamp(cl.outYTop - cl.outYBot + 1, 1, 1024));
                const bool isFieryOut = (outR >= 175u && outR > static_cast<uint32_t>(outB) * 2u);
                const bool emitGeometryOk = isFieryOut || (!cl.isGrounded && outH <= 10u);
                const bool keepDirectEmit = emitGeometryOk && (
                    (parentDetailLevel == 1u)
                        ? (cl.directEmitCount >= 2u && avgBlk >= 8u)
                        : (cl.directEmitCount >= 3u && avgBlk >= 12u)
                );
                const uint8_t outFlags = static_cast<uint8_t>(
                    (cl.flags & ~kSpanFlagEmissive) |
                    (keepDirectEmit ? kSpanFlagEmissive : 0u)
                );
                // Only preserve grass metaPayload (1..2) when majority of non-water children are grass
                // (prevents submerged sand/gravel/stone shoreline cells from inheriting grassShift & proc flora!)
                const bool majorityGrass = (!cl.isWater && (cl.grassMetaVotes * 2u >= w));
                const uint8_t payload = cl.isWater
                    ? static_cast<uint8_t>(std::min<uint32_t>(cl.metaSum / w, 63u) & kSpanMetaPayloadMask)
                    : (majorityGrass ? static_cast<uint8_t>(cl.metaPayload & kSpanMetaPayloadMask) : 0u);
                const uint8_t outMeta = static_cast<uint8_t>(
                    payload |
                    ((avgBlk > 0u && cl.coolLight) ? kSpanMetaCoolLight : 0u) |
                    (cl.netherCeiling ? kSpanMetaNetherCeiling : 0u)
                );
                outParent.spans.push_back(ColumnSpan::Make(
                    cl.outYTop, outH, cl.skyMax, avgBlk, outFlags, outR, outG, outB, outMeta
                ));
            }
        }
    }
    outParent.colOffsets[kSectionColumns] = static_cast<uint32_t>(outParent.spans.size());
}

} // namespace bedrocklod::lod
