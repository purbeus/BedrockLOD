#include "lod_common.hlsli"

StructuredBuffer<LodQuad> g_QuadArena : register(t0);

float4 VSLodShadow(uint vertexId : SV_VertexID) : SV_Position {
    uint blockStep = g_SecMeta & 0xFFu;
    uint quadBase  = g_SecMeta >> 8u;
    uint quadIdx   = quadBase + (vertexId / 6u);
    uint triVert   = vertexId % 6u;

    LodQuad q = g_QuadArena[quadIdx];
    float3 worldPos, nrm, alb;
    float skyL, blkL, ao;
    uint flags;
    UnpackLodQuadVertex(q, triVert, g_SecOriginBlocks, blockStep, worldPos, nrm, alb, skyL, blkL, flags, ao);

    float3 relPos = worldPos - g_ShadowOrigin.xyz;
    return mul(float4(relPos, 1.0), g_SunViewProj);
}
