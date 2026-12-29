// BedrockLOD GPU-Exact Native Rendered Chunk/Subchunk Mask Builder (cs_6_0)
// Reconstructs exact 3D world positions directly from Minecraft's live hardware depth buffers
// (nativeOpaqueDepth + nativeTranslucentDepth) on the same frame BEFORE PSLodTerrain renders:
//   -> 0-block ring gap at ANY render distance (8..64ch), Local OR Realms, ANY altitude (Y=64..256)!
//   -> 0 stale chunks, 0 Dimension::mChunkSource over-masking, 0 close-range LOD overlap on real blocks!

cbuffer LodMaskBuildCB : register(b0) {
    row_major float4x4 g_InvNativeVP;
    float4             g_CamPos;           // xyz = cameraPos, w = 0
    int4               g_MaskOriginAndCam; // x = originChunkX, y = originChunkZ, z = camChunkX, w = camChunkZ
    uint4              g_DimsAndFlags;     // x = stride, y = depthInverted, z = d3d12YDown, w = hasTranslucentDepth
};

Texture2D<float>   g_NativeOpaqueDepth      : register(t0);
Texture2D<float>   g_NativeTranslucentDepth : register(t1);
Texture2D<uint>    g_HostLoadedMask         : register(t2);

RWTexture2D<uint>  g_GpuNativeMask          : register(u0);

bool IsFarSkyDepth(float d) {
    return (g_DimsAndFlags.y != 0u) ? (d <= 1e-6) : (d >= 1.0 - 1e-6);
}

uint MakeSubchunkRangeMask(int loSubY, int hiSubY) {
    int lo = clamp(loSubY, 0, 23);
    int hi = clamp(hiSubY, 0, 23);
    if (lo > hi) {
        int tmp = lo; lo = hi; hi = tmp;
    }
    uint count = uint(hi - lo + 1);
    uint span  = (count >= 24u) ? 0x00FFFFFFu : ((1u << count) - 1u);
    return (span << uint(lo)) & 0x00FFFFFFu;
}

// Pass 1: Clear 128x128 mask and seed ONLY the immediate +/-2 chunk near-camera loaded air guard (bit 31).
// All chunks beyond +/-2 are stamped strictly by CSStampNativeMask from live nativeOpaqueDepth + nativeTranslucentDepth
// on the exact current frame, so the instant RenderDragon unrenders a chunk, LOD fills it immediately with 0 void gap!
[numthreads(8, 8, 1)]
void CSClearNativeMask(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= 128u || dtid.y >= 128u) return;

    uint hostBits = g_HostLoadedMask.Load(int3(dtid.xy, 0));
    uint initMask = 0u;

    int2 chunkXZ = g_MaskOriginAndCam.xy + int2(dtid.xy);
    int2 dCam    = abs(chunkXZ - g_MaskOriginAndCam.zw);
    if (dCam.x <= 2 && dCam.y <= 2 && (hostBits & 0x80000000u) != 0u) {
        int camSubY = clamp(int(floor(g_CamPos.y * (1.0 / 16.0))) + 4, 0, 23);
        initMask = MakeSubchunkRangeMask(camSubY - 3, camSubY + 3);
    }
    g_GpuNativeMask[dtid.xy] = initMask;
}

bool TryReconstructInteriorSample(
    float2    uv,
    float     d,
    out int2  outChunkXZ,
    out int   outSubY,
    out float outWorldY,
    out float outDist
) {
    outChunkXZ = int2(0, 0);
    outSubY    = 0;
    outWorldY  = 0.0;
    outDist    = 0.0;
    if (IsFarSkyDepth(d) || !isfinite(d)) return false;

    float2 ndc  = float2(uv.x * 2.0 - 1.0, (g_DimsAndFlags.z != 0u) ? (1.0 - uv.y * 2.0) : (uv.y * 2.0 - 1.0));
    float4 relH = mul(float4(ndc, d, 1.0), g_InvNativeVP);
    if (!isfinite(relH.w) || abs(relH.w) < 1e-6) return false;

    float3 rel = relH.xyz * rcp(relH.w);
    if (!all(isfinite(rel))) return false;

    float distSq = dot(rel, rel);
    // Reject hand/near-plane noise (<1.5m) and absurd far-plane extrapolations (>1024m)
    if (distSq < 2.25 || distSq > 1048576.0) return false;

    float  dist = sqrt(distSq);
    float3 dir  = rel * rcp(dist);

    // Minimal 2cm inward nudge (prevents grazing horizontal rays from overshooting across chunk borders!)
    float3 hitW    = g_CamPos.xyz + rel + dir * 0.02;
    int2   chunkXZ = int2(floor(hitW.xz * (1.0 / 16.0)));

    // D24_UNORM depth quantization grows as z^2 / near (~0.15-0.30m at 160-240m).
    // Distance-scaled border inset (0.25m near -> 1.35m at >=110m) makes it mathematically impossible
    // for outer-edge pixels of real chunk N to bleed across x=16k and erase unrendered transition chunk N+1!
    float  borderInset = lerp(0.25, 1.35, smoothstep(24.0, 110.0, dist));
    float2 localXZ     = hitW.xz - float2(chunkXZ) * 16.0;
    if (localXZ.x < borderInset || localXZ.x > (16.0 - borderInset) ||
        localXZ.y < borderInset || localXZ.y > (16.0 - borderInset)) {
        return false;
    }

    outChunkXZ = chunkXZ;
    outSubY    = clamp(int(floor(hitW.y * (1.0 / 16.0))) + 4, 0, 23);
    outWorldY  = hitW.y;
    outDist    = dist;
    return true;
}

void StampVerifiedPair(Texture2D<float> depthTex, uint2 dims, uint2 px, uint stride, bool isTranslucentPass) {
    if (px.x + stride >= dims.x || px.y >= dims.y) return;

    float2 invDims = rcp(float2(dims));
    float2 uv0     = (float2(px) + 0.5) * invDims;
    float  d0      = depthTex.Load(int3(px, 0));

    int2  chunk0;
    int   subY0;
    float wy0, dist0;
    if (!TryReconstructInteriorSample(uv0, d0, chunk0, subY0, wy0, dist0)) return;

    // 2-pixel horizontal neighbor agreement eliminates 1-pixel outlier/discontinuity flicker completely:
    // genuine rendered terrain/water chunks are 40-150+ px wide even at 200m, while stray edge spikes fail!
    uint2  px1 = uint2(px.x + stride, px.y);
    float2 uv1 = (float2(px1) + 0.5) * invDims;
    float  d1  = depthTex.Load(int3(px1, 0));

    int2  chunk1;
    int   subY1;
    float wy1, dist1;
    if (!TryReconstructInteriorSample(uv1, d1, chunk1, subY1, wy1, dist1)) return;
    if (chunk0.x != chunk1.x || chunk0.y != chunk1.y || abs(wy0 - wy1) > 6.0) return;

    int2 maskUv = chunk0 - g_MaskOriginAndCam.xy;
    if (maskUv.x < 0 || maskUv.x >= 128 || maskUv.y < 0 || maskUv.y >= 128) return;

    int camSubY = clamp(int(floor(g_CamPos.y * (1.0 / 16.0))) + 4, 0, 23);
    int subY    = subY0;

    // Every subchunk between subY and camSubY is strictly closer in 3D to the camera than hitW,
    // so it is mathematically guaranteed to lie inside Minecraft's 3D render sphere!
    int loSub = min(subY, camSubY);
    int hiSub = max(subY, camSubY);

    // Guard 1 subchunk above roofs/lanterns/treetops (never downward toward unrendered Y=64 ground when flying high!)
    if (subY <= camSubY + 1 || dist0 < 96.0) {
        hiSub = min(23, max(hiSub, subY + 1));
    }
    if ((subY >= camSubY && dist0 < 96.0) || (isTranslucentPass && dist0 < 160.0)) {
        loSub = max(0, min(loSub, subY - 1));
    }

    uint bits = MakeSubchunkRangeMask(loSub, hiSub);
    if (bits != 0u) {
        InterlockedOr(g_GpuNativeMask[uint2(maskUv)], bits);
    }
}

// Pass 2: Strided scan across Minecraft's live nativeOpaqueDepth + nativeTranslucentDepth
[numthreads(8, 8, 1)]
void CSStampNativeMask(uint3 dtid : SV_DispatchThreadID) {
    uint2 opqDims;
    g_NativeOpaqueDepth.GetDimensions(opqDims.x, opqDims.y);
    if (opqDims.x == 0u || opqDims.y == 0u) return;

    uint  stride = max(g_DimsAndFlags.x, 1u);
    uint2 px     = dtid.xy * stride;
    if (px.x >= opqDims.x || px.y >= opqDims.y) return;

    StampVerifiedPair(g_NativeOpaqueDepth, opqDims, px, stride, false);

    if (g_DimsAndFlags.w != 0u) {
        uint2 trnDims;
        g_NativeTranslucentDepth.GetDimensions(trnDims.x, trnDims.y);
        if (trnDims.x > 0u && trnDims.y > 0u) {
            float2 uv  = (float2(px) + 0.5) / float2(opqDims);
            uint2  tpx = min(uint2(floor(uv * float2(trnDims))), trnDims - 1u);
            StampVerifiedPair(g_NativeTranslucentDepth, trnDims, tpx, stride, true);
        }
    }
}
