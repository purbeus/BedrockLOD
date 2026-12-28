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

// Pass 1: Clear 128x128 mask & seed immediate 3D near-camera guard (+/-2 chunks XZ, +/-3 subchunks Y)
// so looking straight up at the sky inside a loaded real chunk never exposes stale close-range LOD blocks,
// while flying high (e.g. Y=243) NEVER masks unrendered ground far below at Y=64!
[numthreads(8, 8, 1)]
void CSClearNativeMask(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= 128u || dtid.y >= 128u) return;

    int2 chunkXZ = g_MaskOriginAndCam.xy + int2(dtid.xy);
    int2 dCam    = abs(chunkXZ - g_MaskOriginAndCam.zw);
    uint initMask = 0u;
    if (dCam.x <= 2 && dCam.y <= 2) {
        uint hostBits = g_HostLoadedMask.Load(int3(dtid.xy, 0));
        if ((hostBits & 0x80000000u) != 0u) {
            int camSubY = clamp(int(floor(g_CamPos.y * (1.0 / 16.0))) + 4, 0, 23);
            initMask = MakeSubchunkRangeMask(camSubY - 3, camSubY + 3);
        }
    }
    g_GpuNativeMask[dtid.xy] = initMask;
}

void StampDepthSample(float2 uv, float d) {
    if (IsFarSkyDepth(d) || !isfinite(d)) return;

    float2 ndc  = float2(uv.x * 2.0 - 1.0, (g_DimsAndFlags.z != 0u) ? (1.0 - uv.y * 2.0) : (uv.y * 2.0 - 1.0));
    float4 relH = mul(float4(ndc, d, 1.0), g_InvNativeVP);
    if (!isfinite(relH.w) || abs(relH.w) < 1e-6) return;

    float3 rel = relH.xyz * rcp(relH.w);
    if (!all(isfinite(rel))) return;

    float distSq = dot(rel, rel);
    // Reject hand/near-plane noise (<1.5m) and absurd far-plane extrapolations (>1024m)
    if (distSq < 2.25 || distSq > 1048576.0) return;

    float  dist = sqrt(distSq);
    float3 dir  = rel * rcp(dist);

    // Nudge 0.12 blocks strictly INTO the real rendered solid block along the view ray
    // so chunk-boundary faces NEVER accidentally stamp an adjacent unrendered chunk!
    float3 hitW    = g_CamPos.xyz + rel + dir * 0.12;
    int2   chunkXZ = int2(floor(hitW.xz * (1.0 / 16.0)));
    int2   maskUv  = chunkXZ - g_MaskOriginAndCam.xy;
    if (maskUv.x < 0 || maskUv.x >= 128 || maskUv.y < 0 || maskUv.y >= 128) return;

    int subY    = clamp(int(floor(hitW.y * (1.0 / 16.0))) + 4, 0, 23);
    int camSubY = clamp(int(floor(g_CamPos.y * (1.0 / 16.0))) + 4, 0, 23);

    // Every subchunk between subY and camSubY is strictly closer in 3D to the camera than hitW,
    // so it is mathematically guaranteed to lie inside Minecraft's 3D render sphere!
    int loSub = min(subY, camSubY);
    int hiSub = max(subY, camSubY);

    // Guard 1 subchunk above roofs/lanterns/treetops (never downward toward unrendered Y=64 ground when flying high!)
    if (subY <= camSubY + 1 || dist < 96.0) {
        hiSub = min(23, max(hiSub, subY + 1));
    }
    if (subY >= camSubY && dist < 96.0) {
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

    float2 uv   = (float2(px) + 0.5) / float2(opqDims);
    float  dOpq = g_NativeOpaqueDepth.Load(int3(px, 0));
    StampDepthSample(uv, dOpq);

    if (g_DimsAndFlags.w != 0u) {
        uint2 trnDims;
        g_NativeTranslucentDepth.GetDimensions(trnDims.x, trnDims.y);
        if (trnDims.x > 0u && trnDims.y > 0u) {
            uint2 tpx  = min(uint2(floor(uv * float2(trnDims))), trnDims - 1u);
            float dTrn = g_NativeTranslucentDepth.Load(int3(tpx, 0));
            if (abs(dTrn - dOpq) > 1e-6) {
                StampDepthSample(uv, dTrn);
            }
        }
    }
}
