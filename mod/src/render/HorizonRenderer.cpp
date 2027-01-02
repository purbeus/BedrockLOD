#include "render/HorizonRenderer.h"
#include "core/Logger.h"
#include "lod/LodManager.h"

#include "lod/LodTerrainVSDXIL.h"
#include "lod/LodTerrainPSDXIL.h"
#include "lod/LodShadowVSDXIL.h"
#include "lod/LodCompositeVSDXIL.h"
#include "lod/LodCompositePSDXIL.h"
#include "lod/LodMaskClearCSDXIL.h"
#include "lod/LodMaskStampCSDXIL.h"

#include <dxgi1_4.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace bedrocklod::render {
namespace {

D3D12_RESOURCE_BARRIER MakeBarrier(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER b{};
    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter  = after;
    return b;
}

struct FrustumPlane {
    float a, b, c, d;
};

void ExtractReverseZFrustumPlanes(const float m[16], FrustumPlane outPlanes[6]) noexcept {
    // Row-major clip = mul(float4(relPos, 1.0), m):
    //   clip.x = x*m[0] + y*m[4] + z*m[8]  + m[12]
    //   clip.y = x*m[1] + y*m[5] + z*m[9]  + m[13]
    //   clip.z = x*m[2] + y*m[6] + z*m[10] + m[14]
    //   clip.w = x*m[3] + y*m[7] + z*m[11] + m[15]
    outPlanes[0] = { m[3] + m[0], m[7] + m[4], m[11] + m[8],  m[15] + m[12] }; // Left:   w + x >= 0
    outPlanes[1] = { m[3] - m[0], m[7] - m[4], m[11] - m[8],  m[15] - m[12] }; // Right:  w - x >= 0
    outPlanes[2] = { m[3] + m[1], m[7] + m[5], m[11] + m[9],  m[15] + m[13] }; // Bottom: w + y >= 0
    outPlanes[3] = { m[3] - m[1], m[7] - m[5], m[11] - m[9],  m[15] - m[13] }; // Top:    w - y >= 0
    outPlanes[4] = { m[2],        m[6],        m[10],         m[14]         }; // Far:    z >= 0 (Reverse-Z)
    outPlanes[5] = { m[3] - m[2], m[7] - m[6], m[11] - m[10], m[15] - m[14] }; // Near:   w - z >= 0 (Reverse-Z)
}

inline bool AabbIntersectsFrustum(
    const FrustumPlane planes[6],
    float minX, float minY, float minZ,
    float maxX, float maxY, float maxZ
) noexcept {
    for (int i = 0; i < 6; ++i) {
        const FrustumPlane& p = planes[i];
        const float px = (p.a >= 0.0f) ? maxX : minX;
        const float py = (p.b >= 0.0f) ? maxY : minY;
        const float pz = (p.c >= 0.0f) ? maxZ : minZ;
        if (p.a * px + p.b * py + p.c * pz + p.d < 0.0f) {
            return false;
        }
    }
    return true;
}

void Mul4x4RowMajor(const float a[16], const float b[16], float out[16]) noexcept {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            out[r * 4 + c] =
                a[r * 4 + 0] * b[0 * 4 + c] +
                a[r * 4 + 1] * b[1 * 4 + c] +
                a[r * 4 + 2] * b[2 * 4 + c] +
                a[r * 4 + 3] * b[3 * 4 + c];
        }
    }
}

bool Invert4x4RowMajor(const float mIn[16], float out[16]) noexcept {
    double m[16];
    for (int i = 0; i < 16; ++i) m[i] = static_cast<double>(mIn[i]);
    double inv[16]{};

    inv[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];

    inv[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];

    inv[2]  =  m[1]*m[6]*m[15]  - m[1]*m[7]*m[14]  - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7]  - m[13]*m[3]*m[6];
    inv[6]  = -m[0]*m[6]*m[15]  + m[0]*m[7]*m[14]  + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7]  + m[12]*m[3]*m[6];
    inv[10] =  m[0]*m[5]*m[15]  - m[0]*m[7]*m[13]  - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7]  - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14]  + m[0]*m[6]*m[13]  + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6]  + m[12]*m[2]*m[5];

    inv[3]  = -m[1]*m[6]*m[11]  + m[1]*m[7]*m[10]  + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7]   + m[9]*m[3]*m[6];
    inv[7]  =  m[0]*m[6]*m[11]  - m[0]*m[7]*m[10]  - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7]   - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11]  + m[0]*m[7]*m[9]   + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7]   + m[8]*m[3]*m[5];
    inv[15] =  m[0]*m[5]*m[10]  - m[0]*m[6]*m[9]   - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6]   - m[8]*m[2]*m[5];

    const double det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (!std::isfinite(det) || std::fabs(det) < 1e-12) return false;
    const double invDet = 1.0 / det;
    for (int i = 0; i < 16; ++i) {
        const float v = static_cast<float>(inv[i] * invDet);
        if (!std::isfinite(v)) return false;
        out[i] = v;
    }
    return true;
}

DXGI_FORMAT ResolveDepthSrvFormat(DXGI_FORMAT raw) noexcept {
    switch (raw) {
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    default:
        return DXGI_FORMAT_R32_FLOAT;
    }
}

constexpr D3D12_RESOURCE_STATES kSharedSrvState =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

constexpr uint32_t kSrvsPerSlot = 16u;
constexpr uint64_t kCbSlotStride = 1536ull;

struct alignas(16) LodCompCBData {
    float    compParams[4];
    float    fogColor[4];
    uint32_t sizes[4];
};

struct alignas(16) LodMaskBuildCBData {
    float    invNativeVP[16];
    float    camPos[4];
    int32_t  maskOriginAndCam[4];
    uint32_t dimsAndFlags[4];
};

} // namespace

HorizonRenderer& HorizonRenderer::Instance() noexcept {
    static HorizonRenderer* sInst = new HorizonRenderer();
    return *sInst;
}

bool HorizonRenderer::Initialize(ID3D12Device* device, ID3D12CommandQueue* queue, uint32_t hostVramTierHint) noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    return InitializeLocked(device, queue, hostVramTierHint);
}

void HorizonRenderer::QueryCachedDxgiVram(ID3D12Device* dev, uint64_t& outDedicatedBytes, uint32_t& outUsedMb, uint32_t& outBudgetMb) noexcept {
    outDedicatedBytes = mDedicatedVramBytes;
    outUsedMb         = 0u;
    outBudgetMb       = 0u;
    if (dev == nullptr) return;
    const LUID luid = dev->GetAdapterLuid();
    if (!mCachedAdapter ||
        mCachedAdapterLuid.LowPart != luid.LowPart ||
        mCachedAdapterLuid.HighPart != luid.HighPart) {
        mCachedAdapter.Reset();
        Microsoft::WRL::ComPtr<IDXGIFactory4> fac;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) && fac) {
            Microsoft::WRL::ComPtr<IDXGIAdapter3> adp;
            if (SUCCEEDED(fac->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adp))) && adp) {
                mCachedAdapter     = std::move(adp);
                mCachedAdapterLuid = luid;
                DXGI_ADAPTER_DESC1 ad{};
                if (SUCCEEDED(mCachedAdapter->GetDesc1(&ad))) {
                    mDedicatedVramBytes = ad.DedicatedVideoMemory;
                    outDedicatedBytes   = mDedicatedVramBytes;
                    core::SettingsManager::Instance().DetectRuntimeEnvironment(ad.Description);
                }
            }
        }
    }
    if (mCachedAdapter) {
        DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
        if (SUCCEEDED(mCachedAdapter->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
            outUsedMb   = static_cast<uint32_t>(vmi.CurrentUsage / (1024ull * 1024ull));
            outBudgetMb = static_cast<uint32_t>(vmi.Budget / (1024ull * 1024ull));
        }
    }
}

void HorizonRenderer::EnsureTimestampResources(ID3D12Device* device, ID3D12CommandQueue* queue) noexcept {
    if (mTsQueryHeap && mTsReadback && mGpuTsFreq > 0ull) return;
    if (device == nullptr || queue == nullptr) return;
    UINT64 freq = 0ull;
    if (FAILED(queue->GetTimestampFrequency(&freq)) || freq == 0ull) return;

    D3D12_QUERY_HEAP_DESC qd{};
    qd.Type  = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = kFrameSlots * kTsQueriesPerSlot;
    if (FAILED(device->CreateQueryHeap(&qd, IID_PPV_ARGS(&mTsQueryHeap)))) return;

    D3D12_HEAP_PROPERTIES rbHp{};
    rbHp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width            = static_cast<UINT64>(kFrameSlots * kTsQueriesPerSlot) * sizeof(UINT64);
    rd.Height           = 1u;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels        = 1u;
    rd.SampleDesc.Count = 1u;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(
            &rbHp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&mTsReadback)))) {
        mTsQueryHeap.Reset();
        return;
    }
    mGpuTsFreq = freq;
    std::memset(mTsSlotValid, 0, sizeof(mTsSlotValid));
}

void HorizonRenderer::BakeStaticSrvsForSlot(ID3D12Device* device, uint32_t slot) noexcept {
    if (device == nullptr || !mSrvHeap || !mArena.QuadBuffer() || !mShadowMap || !mHeightClipTex || !mColorClipTex || !mGpuNativeMaskTex) return;
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = mSrvHeap->GetCPUDescriptorHandleForHeapStart();
    srvCpu.ptr += static_cast<SIZE_T>(slot * kSrvsPerSlot) * mSrvStep;

    D3D12_SHADER_RESOURCE_VIEW_DESC qbSrv{};
    qbSrv.Format                     = DXGI_FORMAT_UNKNOWN;
    qbSrv.ViewDimension              = D3D12_SRV_DIMENSION_BUFFER;
    qbSrv.Shader4ComponentMapping    = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    qbSrv.Buffer.NumElements         = mArena.MaxQuadCapacity();
    qbSrv.Buffer.StructureByteStride = sizeof(lod::LodQuad);
    device->CreateShaderResourceView(mArena.QuadBuffer(), &qbSrv, srvCpu);

    D3D12_CPU_DESCRIPTOR_HANDLE srv1 = srvCpu; srv1.ptr += mSrvStep;
    D3D12_SHADER_RESOURCE_VIEW_DESC smSrv{};
    smSrv.Format = DXGI_FORMAT_R16_UNORM; smSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    smSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; smSrv.Texture2D.MipLevels = 1u;
    device->CreateShaderResourceView(mShadowMap.Get(), &smSrv, srv1);

    D3D12_CPU_DESCRIPTOR_HANDLE srv2 = srv1; srv2.ptr += mSrvStep;
    device->CreateShaderResourceView(mHeightClipTex.Get(), &smSrv, srv2);

    D3D12_CPU_DESCRIPTOR_HANDLE srv3 = srv2; srv3.ptr += mSrvStep;
    D3D12_SHADER_RESOURCE_VIEW_DESC colSrv{};
    colSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; colSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    colSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; colSrv.Texture2D.MipLevels = 1u;
    device->CreateShaderResourceView(mColorClipTex.Get(), &colSrv, srv3);

    D3D12_CPU_DESCRIPTOR_HANDLE srv4 = srv3; srv4.ptr += mSrvStep;
    D3D12_SHADER_RESOURCE_VIEW_DESC maskSrv{};
    maskSrv.Format = DXGI_FORMAT_R32_UINT; maskSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    maskSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; maskSrv.Texture2D.MipLevels = 1u;
    device->CreateShaderResourceView(mGpuNativeMaskTex.Get(), &maskSrv, srv4);

    mBakedSrvEpoch[slot] = mStaticSrvEpoch;
}

bool HorizonRenderer::InitializeLocked(ID3D12Device* device, ID3D12CommandQueue* queue, uint32_t hostVramTierHint) noexcept {
    if (mInitialized && mDevice == device) return true;
    if (device == nullptr) return false;

    mDevice           = device;
    mQueue            = queue;
    mHostVramTierHint = hostVramTierHint;

    uint32_t usedMb = 0u, budgetMb = 0u;
    QueryCachedDxgiVram(device, mDedicatedVramBytes, usedMb, budgetMb);
    const auto tier = core::SettingsManager::Instance().ResolveActiveVramTier(mDedicatedVramBytes, hostVramTierHint);
    mLowVramTier          = (tier == core::VramTier::LowVram4GB);
    mAllocatedLowVramTier = mLowVramTier;
    // Always preserve RGBA16F on all tiers so alphaTag (water/solid/blocklit/emissive) is NEVER lost on LowVram4GB!
    mColorFmt             = DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (!mArenaFence) {
        device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&mArenaFence));
        mArenaFenceVal = 0ull;
    }

    if (!EnsurePipelines(device) ||
        !mArena.Initialize(device, mLowVramTier) ||
        !EnsureShadowAndClipmap(device, mLowVramTier)) {
        core::LogError("[HorizonRenderer] Initialization failed!");
        return false;
    }
    ++mStaticSrvEpoch;
    std::memset(mBakedSrvEpoch, 0, sizeof(mBakedSrvEpoch));
    EnsureTimestampResources(device, queue);

    lod::LodManager::Instance().Start(mLowVramTier);
    mInitialized = true;
    core::LogFormat("INFO", "[HorizonRenderer] Initialized (tier=%s, shadowRes=%u, dedicatedVRAM=%lluMB)",
                    mLowVramTier ? "LowVram4GB" : "Desktop8GB+", mShadowMapRes,
                    static_cast<unsigned long long>(mDedicatedVramBytes / (1024ull * 1024ull)));
    return true;
}

bool HorizonRenderer::EnsurePipelines(ID3D12Device* device) noexcept {
    // 1. Graphics Root Signature: b0 (CBV), b1 (4x32-bit root constants), t0..t4 (SRV table)
    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors                    = 5u; // t0=QuadArena, t1=ShadowMap, t2=HeightClipmap, t3=ColorClipmap, t4=NativeChunkMask
    srvRange.BaseShaderRegister                = 0u;
    srvRange.RegisterSpace                     = 0u;
    srvRange.OffsetInDescriptorsFromTableStart = 0u;

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0u;
    params[0].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.ShaderRegister = 1u;
    params[1].Constants.Num32BitValues = 4u;
    params[1].ShaderVisibility         = D3D12_SHADER_VISIBILITY_VERTEX;

    params[2].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1u;
    params[2].DescriptorTable.pDescriptorRanges   = &srvRange;
    params[2].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC samps[2]{};
    samps[0].Filter           = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    samps[0].AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[0].AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[0].AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[0].ComparisonFunc   = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    samps[0].ShaderRegister   = 0u;
    samps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    samps[1].Filter           = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samps[1].AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[1].AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[1].AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samps[1].ShaderRegister   = 1u;
    samps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters     = 3u;
    rsDesc.pParameters       = params;
    rsDesc.NumStaticSamplers = 2u;
    rsDesc.pStaticSamplers   = samps;

    Microsoft::WRL::ComPtr<ID3DBlob> ser, err;
    if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &ser, &err)) ||
        FAILED(device->CreateRootSignature(0u, ser->GetBufferPointer(), ser->GetBufferSize(), IID_PPV_ARGS(&mGfxRootSig)))) {
        return false;
    }

    if (!RecreateTerrainPso(device)) {
        return false;
    }

    // Tier-1 Distant Shadow Map PSO (Depth-only VS-only, D16_UNORM, LESS_EQUAL + slope bias)
    D3D12_GRAPHICS_PIPELINE_STATE_DESC sp{};
    sp.pRootSignature                = mGfxRootSig.Get();
    sp.VS                            = { kLodShadowVSDXIL, sizeof(kLodShadowVSDXIL) };
    sp.SampleMask                    = UINT_MAX;
    sp.RasterizerState.FillMode      = D3D12_FILL_MODE_SOLID;
    sp.RasterizerState.CullMode      = D3D12_CULL_MODE_NONE;
    sp.RasterizerState.DepthBias     = 120;
    sp.RasterizerState.SlopeScaledDepthBias = 1.6f;
    sp.RasterizerState.DepthClipEnable = TRUE;
    sp.DepthStencilState.DepthEnable = TRUE;
    sp.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    sp.DepthStencilState.DepthFunc   = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    sp.PrimitiveTopologyType         = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    sp.NumRenderTargets              = 0u;
    sp.DSVFormat                     = DXGI_FORMAT_D16_UNORM;
    sp.SampleDesc.Count              = 1u;
    if (FAILED(device->CreateGraphicsPipelineState(&sp, IID_PPV_ARGS(&mShadowPso)))) {
        return false;
    }

    // Standalone Composite Graphics Fullscreen-Triangle PSO (b0 CBV, t0..t2 SRVs -> deferredHdr RTV alpha blend)
    D3D12_DESCRIPTOR_RANGE cSrv{};
    cSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; cSrv.NumDescriptors = 3u; cSrv.BaseShaderRegister = 0u;
    D3D12_ROOT_PARAMETER cp[2]{};
    cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; cp[0].Descriptor.ShaderRegister = 0u; cp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    cp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; cp[1].DescriptorTable = { 1u, &cSrv }; cp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC crs{}; crs.NumParameters = 2u; crs.pParameters = cp;
    ser.Reset(); err.Reset();
    if (FAILED(D3D12SerializeRootSignature(&crs, D3D_ROOT_SIGNATURE_VERSION_1, &ser, &err)) ||
        FAILED(device->CreateRootSignature(0u, ser->GetBufferPointer(), ser->GetBufferSize(), IID_PPV_ARGS(&mCompRootSig)))) {
        return false;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC cpd{};
    cpd.pRootSignature                = mCompRootSig.Get();
    cpd.VS                            = { kLodCompositeVSDXIL, sizeof(kLodCompositeVSDXIL) };
    cpd.PS                            = { kLodCompositePSDXIL, sizeof(kLodCompositePSDXIL) };
    cpd.BlendState.RenderTarget[0].BlendEnable           = TRUE;
    cpd.BlendState.RenderTarget[0].SrcBlend              = D3D12_BLEND_SRC_ALPHA;
    cpd.BlendState.RenderTarget[0].DestBlend             = D3D12_BLEND_INV_SRC_ALPHA;
    cpd.BlendState.RenderTarget[0].BlendOp               = D3D12_BLEND_OP_ADD;
    cpd.BlendState.RenderTarget[0].SrcBlendAlpha         = D3D12_BLEND_ZERO;
    cpd.BlendState.RenderTarget[0].DestBlendAlpha        = D3D12_BLEND_ONE;
    cpd.BlendState.RenderTarget[0].BlendOpAlpha          = D3D12_BLEND_OP_ADD;
    cpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    cpd.SampleMask                    = UINT_MAX;
    cpd.RasterizerState.FillMode      = D3D12_FILL_MODE_SOLID;
    cpd.RasterizerState.CullMode      = D3D12_CULL_MODE_NONE;
    cpd.RasterizerState.DepthClipEnable = FALSE;
    cpd.DepthStencilState.DepthEnable = FALSE;
    cpd.PrimitiveTopologyType         = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    cpd.NumRenderTargets              = 1u;
    cpd.RTVFormats[0]                 = DXGI_FORMAT_R11G11B10_FLOAT;
    cpd.SampleDesc.Count              = 1u;
    if (FAILED(device->CreateGraphicsPipelineState(&cpd, IID_PPV_ARGS(&mCompPso)))) {
        return false;
    }

    // GPU Native Depth -> 128x128 Rendered Subchunk Mask Compute RootSig & PSOs (b0 CBV, t0..t2 SRVs, u0 UAV)
    D3D12_DESCRIPTOR_RANGE mSrvRange{};
    mSrvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; mSrvRange.NumDescriptors = 3u; mSrvRange.BaseShaderRegister = 0u;
    D3D12_DESCRIPTOR_RANGE mUavRange{};
    mUavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; mUavRange.NumDescriptors = 1u; mUavRange.BaseShaderRegister = 0u;
    D3D12_ROOT_PARAMETER mp[3]{};
    mp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; mp[0].Descriptor.ShaderRegister = 0u; mp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    mp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; mp[1].DescriptorTable = { 1u, &mSrvRange }; mp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    mp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; mp[2].DescriptorTable = { 1u, &mUavRange }; mp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC mrs{}; mrs.NumParameters = 3u; mrs.pParameters = mp;
    ser.Reset(); err.Reset();
    if (FAILED(D3D12SerializeRootSignature(&mrs, D3D_ROOT_SIGNATURE_VERSION_1, &ser, &err)) ||
        FAILED(device->CreateRootSignature(0u, ser->GetBufferPointer(), ser->GetBufferSize(), IID_PPV_ARGS(&mMaskBuildRootSig)))) {
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC clrPso{};
    clrPso.pRootSignature = mMaskBuildRootSig.Get();
    clrPso.CS = { kLodMaskClearCSDXIL, sizeof(kLodMaskClearCSDXIL) };
    if (FAILED(device->CreateComputePipelineState(&clrPso, IID_PPV_ARGS(&mMaskClearPso)))) {
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC stpPso{};
    stpPso.pRootSignature = mMaskBuildRootSig.Get();
    stpPso.CS = { kLodMaskStampCSDXIL, sizeof(kLodMaskStampCSDXIL) };
    if (FAILED(device->CreateComputePipelineState(&stpPso, IID_PPV_ARGS(&mMaskStampPso)))) {
        return false;
    }

    // Descriptor heaps & CB ring
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kFrameSlots * kSrvsPerSlot; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&mSrvHeap)))) return false;

    D3D12_DESCRIPTOR_HEAP_DESC rd{}; rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; rd.NumDescriptors = 3u;
    if (FAILED(device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&mRtvHeap)))) return false;

    D3D12_DESCRIPTOR_HEAP_DESC dd{}; dd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; dd.NumDescriptors = 2u;
    if (FAILED(device->CreateDescriptorHeap(&dd, IID_PPV_ARGS(&mDsvHeap)))) return false;

    mSrvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    mRtvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    mDsvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

    D3D12_HEAP_PROPERTIES upHp{}; upHp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC cbd{};
    cbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    cbd.Width = kFrameSlots * kCbSlotStride; cbd.Height = 1u; cbd.DepthOrArraySize = 1u; cbd.MipLevels = 1u;
    cbd.SampleDesc.Count = 1u; cbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &cbd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&mCbUpload)))) {
        return false;
    }
    const D3D12_RANGE emptyR{ 0u, 0u };
    return SUCCEEDED(mCbUpload->Map(0u, &emptyR, reinterpret_cast<void**>(&mMappedCb)));
}

bool HorizonRenderer::RecreateTerrainPso(ID3D12Device* device) noexcept {
    if (!device || !mGfxRootSig) return false;
    mTerrainPso.Reset();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC tp{};
    tp.pRootSignature                = mGfxRootSig.Get();
    tp.VS                            = { kLodTerrainVSDXIL, sizeof(kLodTerrainVSDXIL) };
    tp.PS                            = { kLodTerrainPSDXIL, sizeof(kLodTerrainPSDXIL) };
    tp.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    tp.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED;
    tp.SampleMask                    = UINT_MAX;
    tp.RasterizerState.FillMode      = D3D12_FILL_MODE_SOLID;
    tp.RasterizerState.CullMode      = D3D12_CULL_MODE_BACK;
    tp.RasterizerState.FrontCounterClockwise = TRUE; // RH outward winding (CCW in D3D12 screen space)
    tp.RasterizerState.DepthClipEnable = TRUE;
    tp.DepthStencilState.DepthEnable = TRUE;
    tp.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    tp.DepthStencilState.DepthFunc   = D3D12_COMPARISON_FUNC_GREATER_EQUAL; // Reverse-Z!
    tp.PrimitiveTopologyType         = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    tp.NumRenderTargets              = 2u;
    tp.RTVFormats[0]                 = mColorFmt;
    tp.RTVFormats[1]                 = DXGI_FORMAT_R32_FLOAT;
    tp.DSVFormat                     = DXGI_FORMAT_D32_FLOAT;
    tp.SampleDesc.Count              = 1u;
    return SUCCEEDED(device->CreateGraphicsPipelineState(&tp, IID_PPV_ARGS(&mTerrainPso)));
}

void HorizonRenderer::DrainQueueIdle() noexcept {
    if (!mDevice || !mQueue) return;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    if (FAILED(mDevice->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || !fence) return;
    HANDLE ev = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) return;
    if (SUCCEEDED(mQueue->Signal(fence.Get(), 1ull))) {
        if (fence->GetCompletedValue() < 1ull) {
            fence->SetEventOnCompletion(1ull, ev);
            ::WaitForSingleObject(ev, 1000u);
        }
    }
    ::CloseHandle(ev);
}

bool HorizonRenderer::ReallocateForTier(ID3D12Device* device, bool lowVram) noexcept {
    if (!device) return false;
    DrainQueueIdle();

    mLodColor.Reset();
    mLodLinearDepth.Reset();
    mLodReverseZ.Reset();
    mOutW = 0u;
    mOutH = 0u;

    mLowVramTier = lowVram;
    mColorFmt    = DXGI_FORMAT_R16G16B16A16_FLOAT;

    if (!RecreateTerrainPso(device)) {
        core::LogError("[HorizonRenderer] ReallocateForTier: RecreateTerrainPso failed!");
        mInitialized = false;
        return false;
    }

    mArena.Shutdown();
    mArenaFence.Reset();
    mArenaFenceVal = 0ull;
    if (!mArena.Initialize(device, lowVram)) {
        core::LogError("[HorizonRenderer] ReallocateForTier: LodGpuArena::Initialize failed!");
        mInitialized = false;
        return false;
    }

    if (mHeightClipUpload && mMappedHeightClip) {
        mHeightClipUpload->Unmap(0u, nullptr);
        mMappedHeightClip = nullptr;
    }
    if (mColorClipUpload && mMappedColorClip) {
        mColorClipUpload->Unmap(0u, nullptr);
        mMappedColorClip = nullptr;
    }
    if (mNativeMaskUpload && mMappedNativeMask) {
        mNativeMaskUpload->Unmap(0u, nullptr);
        mMappedNativeMask = nullptr;
    }
    mShadowMap.Reset();
    mHeightClipTex.Reset();
    mHeightClipUpload.Reset();
    mColorClipTex.Reset();
    mColorClipUpload.Reset();
    mNativeMaskTex.Reset();
    mNativeMaskUpload.Reset();
    mGpuNativeMaskTex.Reset();
    if (!EnsureShadowAndClipmap(device, lowVram)) {
        core::LogError("[HorizonRenderer] ReallocateForTier: EnsureShadowAndClipmap failed!");
        mInitialized = false;
        return false;
    }

    mAllocatedLowVramTier = lowVram;
    mLastShadowCam[0] = 1e9f; mLastShadowCam[1] = 0.0f; mLastShadowCam[2] = 1e9f;
    mShadowDirty.store(true, std::memory_order_release);
    mShadowPendingUploads = 0u;
    mHeightClipDirty      = true;

    lod::LodManager::Instance().OnTierChanged(lowVram);
    core::LogFormat("INFO", "[HorizonRenderer] Live VRAM tier switched -> %s (arena=%lluMB staging=%lluMB shadow=%ux%u fmt=RGBA16F)",
                    lowVram ? "LowVram4GB" : "Desktop8GB+",
                    static_cast<unsigned long long>(mArena.ArenaBytes() / (1024ull * 1024ull)),
                    static_cast<unsigned long long>(mArena.StagingBytes() / (1024ull * 1024ull)),
                    mShadowMapRes, mShadowMapRes);
    return true;
}

bool HorizonRenderer::EnsureShadowAndClipmap(ID3D12Device* device, bool lowVram) noexcept {
    mShadowMapRes   = lowVram ? 1024u : 2048u;
    mShadowRadius   = lowVram ? 1280.0f : 2048.0f;
    mClipSizeBlocks = lowVram ? 4096.0f : 8192.0f;

    D3D12_HEAP_PROPERTIES defHp{}; defHp.Type = D3D12_HEAP_TYPE_DEFAULT;

    // Tier 1: D16_UNORM Shadow Map (R16_TYPELESS for DSV + SRV)
    D3D12_RESOURCE_DESC sd{};
    sd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    sd.Width = mShadowMapRes; sd.Height = mShadowMapRes;
    sd.DepthOrArraySize = 1u; sd.MipLevels = 1u;
    sd.Format = DXGI_FORMAT_R16_TYPELESS;
    sd.SampleDesc.Count = 1u;
    sd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE sClr{}; sClr.Format = DXGI_FORMAT_D16_UNORM; sClr.DepthStencil.Depth = 1.0f;
    if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &sd,
            kSharedSrvState, &sClr, IID_PPV_ARGS(&mShadowMap)))) {
        return false;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE shadDsv = mDsvHeap->GetCPUDescriptorHandleForHeapStart();
    shadDsv.ptr += mDsvStep;
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvD{};
    dsvD.Format = DXGI_FORMAT_D16_UNORM; dsvD.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(mShadowMap.Get(), &dsvD, shadDsv);

    // Tier 2: 512x512 R16_UNORM Heightfield Clipmap (0.5 MB GPU VRAM) + 512x512 RGBA8_UNORM Top-Color Clipmap (1.0 MB GPU VRAM)
    D3D12_RESOURCE_DESC hd{};
    hd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    hd.Width = kHeightClipDim; hd.Height = kHeightClipDim;
    hd.DepthOrArraySize = 1u; hd.MipLevels = 1u;
    hd.Format = DXGI_FORMAT_R16_UNORM;
    hd.SampleDesc.Count = 1u;
    if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &hd,
            kSharedSrvState, nullptr, IID_PPV_ARGS(&mHeightClipTex)))) {
        return false;
    }

    D3D12_RESOURCE_DESC cd = hd;
    cd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &cd,
            kSharedSrvState, nullptr, IID_PPV_ARGS(&mColorClipTex)))) {
        return false;
    }

    D3D12_HEAP_PROPERTIES upHp{}; upHp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC hud{};
    hud.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    hud.Width = static_cast<uint64_t>(kFrameSlots) * static_cast<uint64_t>(kHeightClipDim) * kHeightClipDim * 2ull;
    hud.Height = 1u; hud.DepthOrArraySize = 1u; hud.MipLevels = 1u;
    hud.SampleDesc.Count = 1u; hud.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &hud,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&mHeightClipUpload)))) {
        return false;
    }
    const D3D12_RANGE emptyR{ 0u, 0u };
    if (FAILED(mHeightClipUpload->Map(0u, &emptyR, reinterpret_cast<void**>(&mMappedHeightClip)))) return false;

    D3D12_RESOURCE_DESC cud = hud;
    cud.Width = static_cast<uint64_t>(kFrameSlots) * static_cast<uint64_t>(kHeightClipDim) * kHeightClipDim * 4ull;
    if (FAILED(device->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &cud,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&mColorClipUpload)))) {
        return false;
    }
    if (FAILED(mColorClipUpload->Map(0u, &emptyR, reinterpret_cast<void**>(&mMappedColorClip)))) return false;

    // 64 KB Per-Chunk/Per-Subchunk Live Native Chunk Mask (128x128 R32_UINT, row pitch = 512B aligned to 256B!)
    D3D12_RESOURCE_DESC md{};
    md.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    md.Width = kNativeMaskDim; md.Height = kNativeMaskDim;
    md.DepthOrArraySize = 1u; md.MipLevels = 1u;
    md.Format = DXGI_FORMAT_R32_UINT;
    md.SampleDesc.Count = 1u;
    if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &md,
            kSharedSrvState, nullptr, IID_PPV_ARGS(&mNativeMaskTex)))) {
        return false;
    }
    D3D12_RESOURCE_DESC gmd = md;
    gmd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &gmd,
            kSharedSrvState, nullptr, IID_PPV_ARGS(&mGpuNativeMaskTex)))) {
        return false;
    }
    D3D12_RESOURCE_DESC mud = hud;
    mud.Width = static_cast<uint64_t>(kFrameSlots) * static_cast<uint64_t>(kNativeMaskDim) * kNativeMaskDim * 4ull;
    if (FAILED(device->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &mud,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&mNativeMaskUpload)))) {
        return false;
    }
    if (FAILED(mNativeMaskUpload->Map(0u, &emptyR, reinterpret_cast<void**>(&mMappedNativeMask)))) return false;
    mNativeMaskCpu.assign(static_cast<size_t>(kNativeMaskDim) * kNativeMaskDim, 0u);
    mLastMaskUploadFrame = 0ull;

    mHeightClipCpu.assign(static_cast<size_t>(kHeightClipDim) * kHeightClipDim, 0u);
    mColorClipCpu.assign(static_cast<size_t>(kHeightClipDim) * kHeightClipDim, 0u);
    mClipDetailCpu.assign(static_cast<size_t>(kHeightClipDim) * kHeightClipDim, 255u);
    mShadowDirty.store(true, std::memory_order_release);
    mHeightClipDirty = true;
    ++mStaticSrvEpoch;
    return true;
}

bool HorizonRenderer::EnsureRenderTargets(ID3D12Device* device, uint32_t w, uint32_t h) noexcept {
    if (w == 0u || h == 0u) return false;
    if (mLodColor && mLodLinearDepth && mLodReverseZ && mOutW == w && mOutH == h) return true;

    if (mLodColor || mLodLinearDepth || mLodReverseZ) {
        DrainQueueIdle();
    }
    mLodColor.Reset();
    mLodLinearDepth.Reset();
    mLodReverseZ.Reset();

    D3D12_HEAP_PROPERTIES defHp{}; defHp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1u; d.MipLevels = 1u; d.SampleDesc.Count = 1u;

    d.Format = mColorFmt;
    d.Flags  = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE clr0{}; clr0.Format = mColorFmt;
    if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &d,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &clr0, IID_PPV_ARGS(&mLodColor)))) return false;

    d.Format = DXGI_FORMAT_R32_FLOAT;
    D3D12_CLEAR_VALUE clr1{}; clr1.Format = DXGI_FORMAT_R32_FLOAT;
    if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &d,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &clr1, IID_PPV_ARGS(&mLodLinearDepth)))) return false;

    d.Format = DXGI_FORMAT_D32_FLOAT;
    d.Flags  = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE dClr{}; dClr.Format = DXGI_FORMAT_D32_FLOAT; dClr.DepthStencil.Depth = 0.0f; // Reverse-Z clear!
    if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &d,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &dClr, IID_PPV_ARGS(&mLodReverseZ)))) return false;

    D3D12_CPU_DESCRIPTOR_HANDLE r0 = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE r1 = r0; r1.ptr += mRtvStep;
    device->CreateRenderTargetView(mLodColor.Get(), nullptr, r0);
    device->CreateRenderTargetView(mLodLinearDepth.Get(), nullptr, r1);
    device->CreateDepthStencilView(mLodReverseZ.Get(), nullptr, mDsvHeap->GetCPUDescriptorHandleForHeapStart());

    mOutW = w;
    mOutH = h;
    return true;
}

void HorizonRenderer::OnBeforeResize() noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mLodColor || mLodLinearDepth || mLodReverseZ) {
        DrainQueueIdle();
    }
    mLodColor.Reset();
    mLodLinearDepth.Reset();
    mLodReverseZ.Reset();
    mOutW = 0u;
    mOutH = 0u;
    mLastShadowCam[0] = 1e9f; mLastShadowCam[1] = 0.0f; mLastShadowCam[2] = 1e9f;
    mShadowDirty.store(true, std::memory_order_release);
}

void HorizonRenderer::Shutdown(bool processTerminating) noexcept {
    lod::LodManager::Instance().Stop();
    if (processTerminating) {
        mInitialized = false;
        return;
    }
    std::lock_guard<std::mutex> lock(mMutex);
    DrainQueueIdle();
    if (mCbUpload && mMappedCb) { mCbUpload->Unmap(0u, nullptr); mMappedCb = nullptr; }
    if (mHeightClipUpload && mMappedHeightClip) { mHeightClipUpload->Unmap(0u, nullptr); mMappedHeightClip = nullptr; }
    if (mColorClipUpload && mMappedColorClip) { mColorClipUpload->Unmap(0u, nullptr); mMappedColorClip = nullptr; }
    if (mNativeMaskUpload && mMappedNativeMask) { mNativeMaskUpload->Unmap(0u, nullptr); mMappedNativeMask = nullptr; }
    mArena.Shutdown();
    mArenaFence.Reset();
    mArenaFenceVal = 0ull;
    mTsReadback.Reset(); mTsQueryHeap.Reset(); mGpuTsFreq = 0ull;
    std::memset(mTsSlotValid, 0, sizeof(mTsSlotValid));
    mCachedAdapter.Reset(); mCachedAdapterLuid = {};
    mLodColor.Reset(); mLodLinearDepth.Reset(); mLodReverseZ.Reset();
    mShadowMap.Reset(); mHeightClipTex.Reset(); mHeightClipUpload.Reset();
    mColorClipTex.Reset(); mColorClipUpload.Reset();
    mNativeMaskTex.Reset(); mNativeMaskUpload.Reset(); mGpuNativeMaskTex.Reset();
    mCbUpload.Reset(); mSrvHeap.Reset(); mRtvHeap.Reset(); mDsvHeap.Reset();
    mTerrainPso.Reset(); mShadowPso.Reset(); mCompPso.Reset();
    mMaskClearPso.Reset(); mMaskStampPso.Reset(); mMaskBuildRootSig.Reset();
    mGfxRootSig.Reset(); mCompRootSig.Reset();
    mInitialized = false;
}

void HorizonRenderer::OnWorldReset(int32_t newDimId) noexcept {
    mPendingArenaClear.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mMutex);
        // Defer mArena.ClearAllSections() to RecordLodPasses after DrainQueueIdle() so in-flight GPU draws never race!
        std::fill(mHeightClipCpu.begin(), mHeightClipCpu.end(), 0u);
        std::fill(mColorClipCpu.begin(), mColorClipCpu.end(), 0u);
        std::fill(mClipDetailCpu.begin(), mClipDetailCpu.end(), 255u);
        mLastShadowCam[0] = 1e9f; mLastShadowCam[1] = 0.0f; mLastShadowCam[2] = 1e9f;
        mShadowDirty.store(true, std::memory_order_release);
        mHeightClipDirty = true;
        mHasFrameIn      = false;
    }
    lod::LodManager::Instance().OnWorldOrDimensionChanged(newDimId);
}

void HorizonRenderer::UpdateFrameInput(const BedrockLodFrameInputV1& input) noexcept {
    // G-06: Guard against NaN/Inf camera coordinates and view matrices before any floor/int32/GPU matrix ingestion
    if (!std::isfinite(input.cameraPos[0]) || !std::isfinite(input.cameraPos[1]) || !std::isfinite(input.cameraPos[2]) ||
        !std::isfinite(input.fovRadians) || !std::isfinite(input.aspectRatio)) {
        return;
    }
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(input.viewMatrix[i])) return;
    }
    BedrockLodFrameInputV1 clean{};
    const size_t copyBytes = std::min<size_t>(
        (input.structSize > 0u) ? static_cast<size_t>(input.structSize) : sizeof(BedrockLodFrameInputV1),
        sizeof(BedrockLodFrameInputV1)
    );
    std::memcpy(&clean, &input, copyBytes);
    clean.structSize = sizeof(BedrockLodFrameInputV1);
    auto sanitizeFloat = [](float v, float fallback) noexcept -> float {
        return std::isfinite(v) ? v : fallback;
    };
    const bool hasExtEnv = (copyBytes >= offsetof(BedrockLodFrameInputV1, visualFlags) + sizeof(uint32_t));
    const bool hasV2Sync = (copyBytes >= sizeof(BedrockLodFrameInputV1));
    clean.cloudWindOffsetX    = hasExtEnv ? sanitizeFloat(clean.cloudWindOffsetX, 0.0f) : 0.0f;
    clean.cloudWindOffsetZ    = hasExtEnv ? sanitizeFloat(clean.cloudWindOffsetZ, 0.0f) : 0.0f;
    clean.cloudScale          = hasExtEnv ? std::clamp(sanitizeFloat(clean.cloudScale, 1.0f), 0.1f, 8.0f) : 1.0f;
    clean.cloudCoverage       = hasExtEnv ? std::clamp(sanitizeFloat(clean.cloudCoverage, 0.42f), 0.0f, 1.0f) : 0.42f;
    clean.cloudShadowStrength = hasExtEnv ? std::clamp(sanitizeFloat(clean.cloudShadowStrength, 0.65f), 0.0f, 1.0f) : 0.65f;
    clean.animTimeSec         = hasExtEnv ? sanitizeFloat(clean.animTimeSec, clean.frameTimeSec) : sanitizeFloat(clean.frameTimeSec, 0.0f);
    clean.biomeHumidity       = hasExtEnv ? std::clamp(sanitizeFloat(clean.biomeHumidity, 0.5f), 0.0f, 1.0f) : 0.5f;
    clean.visualFlags         = hasExtEnv ? clean.visualFlags : BEDROCK_LOD_VFLAG_CLOUD_SHADOWS;
    clean.packGrassShiftRgb24   = hasV2Sync ? (clean.packGrassShiftRgb24 & 0xFFFFFFu) : 0u;
    clean.packFoliageShiftRgb24 = hasV2Sync ? (clean.packFoliageShiftRgb24 & 0xFFFFFFu) : 0u;
    clean.lodRadianceScale      = hasV2Sync ? std::clamp(sanitizeFloat(clean.lodRadianceScale, 0.0f), 0.0f, 4.0f) : 0.0f;
    clean.nightRadianceScale    = hasV2Sync ? std::clamp(sanitizeFloat(clean.nightRadianceScale, 0.0f), 0.0f, 4.0f) : 0.0f;
    clean.waterReflExposure     = hasV2Sync ? std::clamp(sanitizeFloat(clean.waterReflExposure, 0.0f), 0.0f, 4.0f) : 0.0f;
    clean.cloudAltitudeBlocks   = hasV2Sync ? std::clamp(sanitizeFloat(clean.cloudAltitudeBlocks, 192.0f), 64.0f, 512.0f) : 192.0f;
    clean.detectedNativeRenderDistBlocks = sanitizeFloat(clean.detectedNativeRenderDistBlocks, 256.0f);
    clean.nearPlane      = sanitizeFloat(clean.nearPlane, 0.05f);
    clean.farPlane       = sanitizeFloat(clean.farPlane, 4096.0f);
    clean.sunElevationSin = sanitizeFloat(clean.sunElevationSin, 0.85f);
    clean.rainLevel      = std::clamp(sanitizeFloat(clean.rainLevel, 0.0f), 0.0f, 1.0f);
    clean.timeOfDayNorm  = sanitizeFloat(clean.timeOfDayNorm, 0.25f);
    for (int i = 0; i < 3; ++i) {
        clean.fogColor[i]    = std::max(0.0f, sanitizeFloat(clean.fogColor[i], 0.0f));
        clean.sunRadiance[i] = std::max(0.0f, sanitizeFloat(clean.sunRadiance[i], 0.0f));
        clean.skyZenith[i]   = std::max(0.0f, sanitizeFloat(clean.skyZenith[i], 0.0f));
        clean.skyHorizon[i]  = std::max(0.0f, sanitizeFloat(clean.skyHorizon[i], 0.0f));
    }
    const bool sunFinite = std::isfinite(clean.sunDir[0]) && std::isfinite(clean.sunDir[1]) && std::isfinite(clean.sunDir[2]);
    const float sunLen = sunFinite ? std::sqrt(clean.sunDir[0] * clean.sunDir[0] + clean.sunDir[1] * clean.sunDir[1] + clean.sunDir[2] * clean.sunDir[2]) : 0.0f;
    if (sunLen > 1e-4f) {
        clean.sunDir[0] /= sunLen;
        clean.sunDir[1] /= sunLen;
        clean.sunDir[2] /= sunLen;
    } else {
        clean.sunDir[0] = 0.35f;
        clean.sunDir[1] = 0.85f;
        clean.sunDir[2] = 0.38f;
    }

    bool returningFromIdle = false;
    int32_t prevDim = -1;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        returningFromIdle = !mHasFrameIn;
        prevDim           = mHasFrameIn ? mFrameIn.dimensionId : -1;
        mFrameIn          = clean;
        mHasFrameIn       = true;
        if (hasV2Sync) {
            mPackGrassShiftRgb24   = clean.packGrassShiftRgb24;
            mPackFoliageShiftRgb24 = clean.packFoliageShiftRgb24;
        } else if ((clean.visualFlags & (1u << 6u)) != 0u) {
            const uint32_t payload24 = (clean.visualFlags >> 8u) & 0xFFFFFFu;
            if ((clean.visualFlags & (1u << 7u)) != 0u) mPackFoliageShiftRgb24 = payload24;
            else                                        mPackGrassShiftRgb24   = payload24;
        } else {
            mPackGrassShiftRgb24   = 0u;
            mPackFoliageShiftRgb24 = 0u;
        }
    }
    if (returningFromIdle) {
        if (clean.dimensionId >= 0 && clean.dimensionId != lod::LodManager::Instance().ActiveDimensionId()) {
            lod::LodManager::Instance().OnWorldOrDimensionChanged(clean.dimensionId);
        }
        lod::LodManager::Instance().MarkInWorldActive(true);
    } else if (prevDim >= 0 && clean.dimensionId >= 0 && prevDim != clean.dimensionId) {
        OnWorldReset(clean.dimensionId);
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mFrameIn    = clean;
            mHasFrameIn = true;
        }
        lod::LodManager::Instance().MarkInWorldActive(true);
    }
}

void HorizonRenderer::BuildReverseZViewProj(const BedrockLodFrameInputV1& in, float zNear, float zFar, float out16[16]) const noexcept {
    // Extract pure rotation from Bedrock's view matrix (camera-relative rendering eliminates float32 jitter at large coords!)
    float vRot[16]{};
    std::memcpy(vRot, in.viewMatrix, sizeof(vRot));
    vRot[12] = 0.0f; vRot[13] = 0.0f; vRot[14] = 0.0f; vRot[15] = 1.0f;

    // Build Reverse-Z perspective matrix pixel-locked to Bedrock's exact proj[0]/proj[5] (FOV/sprint/zoom/aspect)
    const float f   = 1.0f / std::tan(std::clamp(in.fovRadians, 0.25f, 2.5f) * 0.5f);
    const float asp = std::max(in.aspectRatio, 0.2f);
    const float p0  = (std::isfinite(in.projMatrixUnjittered[0]) && std::fabs(in.projMatrixUnjittered[0]) > 1e-3f)
        ? in.projMatrixUnjittered[0] : (f / asp);
    const float p5  = (std::isfinite(in.projMatrixUnjittered[5]) && std::fabs(in.projMatrixUnjittered[5]) > 1e-3f)
        ? in.projMatrixUnjittered[5] : f;
    const float n   = std::max(zNear, 1.0f);
    const float farP = std::max(zFar, n + 256.0f);
    const float A   = n / (farP - n);
    const float B   = (farP * n) / (farP - n);

    // Row-major mul(vec, ViewProj): matches Bedrock/VibrantPT convention (Z_view < 0 forward)
    float proj[16]{};
    proj[0]  = p0;
    proj[5]  = p5;
    proj[10] = A;
    proj[11] = -1.0f;
    proj[14] = B;
    proj[15] = 0.0f;

    Mul4x4RowMajor(vRot, proj, out16);
}

void HorizonRenderer::BuildTexelSnappedSunVP(
    const float camPos[3],
    const float sunDir[3],
    float       radiusBlocks,
    uint32_t    mapRes,
    float       out16[16]
) const noexcept {
    float lx = std::isfinite(sunDir[0]) ? sunDir[0] : 0.35f;
    float ly = std::max(std::isfinite(sunDir[1]) ? sunDir[1] : 0.85f, 0.12f);
    float lz = std::isfinite(sunDir[2]) ? sunDir[2] : 0.38f;
    const float ll = std::max(std::sqrt(lx * lx + ly * ly + lz * lz), 1e-4f);
    lx /= ll; ly /= ll; lz /= ll;

    // Up axis avoiding collinearity
    float ux = 0.0f, uy = 1.0f, uz = 0.0f;
    if (std::fabs(ly) > 0.96f) { ux = 0.0f; uy = 0.0f; uz = 1.0f; }

    // Right = normalize(cross(up, L))
    float rx = uy * lz - uz * ly;
    float ry = uz * lx - ux * lz;
    float rz = ux * ly - uy * lx;
    const float rl = std::max(std::sqrt(rx * rx + ry * ry + rz * rz), 1e-5f);
    rx /= rl; ry /= rl; rz /= rl;

    // True up = cross(L, Right)
    ux = ly * rz - lz * ry;
    uy = lz * rx - lx * rz;
    uz = lx * ry - ly * rx;

    // World-texel snapping to eliminate shadow swimming during camera movement!
    const float texelWorld = (2.0f * radiusBlocks) / static_cast<float>(std::max(mapRes, 256u));
    const float camR = camPos[0] * rx + camPos[1] * ry + camPos[2] * rz;
    const float camU = camPos[0] * ux + camPos[1] * uy + camPos[2] * uz;
    const float snapR = std::floor(camR / texelWorld) * texelWorld - camR;
    const float snapU = std::floor(camU / texelWorld) * texelWorld - camU;

    const float invR = 1.0f / radiusBlocks;
    const float zRange = 2.0f * radiusBlocks;
    const float invZ   = 1.0f / zRange;

    // Row-major matrix transforming camera-relative position -> ortho shadow NDC [-1,1]x[-1,1]x[0,1]
    out16[0]  = rx * invR; out16[1]  = ux * invR; out16[2]  = -lx * invZ; out16[3]  = 0.0f;
    out16[4]  = ry * invR; out16[5]  = uy * invR; out16[6]  = -ly * invZ; out16[7]  = 0.0f;
    out16[8]  = rz * invR; out16[9]  = uz * invR; out16[10] = -lz * invZ; out16[11] = 0.0f;
    out16[12] = snapR * invR;
    out16[13] = snapU * invR;
    out16[14] = 0.5f;
    out16[15] = 1.0f;
}

void HorizonRenderer::SplatSectionHeightmap(
    const lod::SectionKey& key,
    const uint16_t         maxH[lod::kSectionColumns],
    const uint32_t         topCol[lod::kSectionColumns]
) noexcept {
    const size_t totalTexels = static_cast<size_t>(kHeightClipDim) * kHeightClipDim;
    if (mHeightClipCpu.size() != totalTexels) return;
    if (mClipDetailCpu.size() != totalTexels) mClipDetailCpu.assign(totalTexels, 255u);
    const bool hasColor = (mColorClipCpu.size() == totalTexels);
    const float step = static_cast<float>(1u << key.detailLevel);
    const float ox   = static_cast<float>(key.secX * (static_cast<int32_t>(lod::kSectionGridDim) << key.detailLevel));
    const float oz   = static_cast<float>(key.secZ * (static_cast<int32_t>(lod::kSectionGridDim) << key.detailLevel));
    const float invClip = static_cast<float>(kHeightClipDim) / mClipSizeBlocks;
    const float texelBlocks = mClipSizeBlocks / static_cast<float>(kHeightClipDim);
    // Use stride 2 on fine rings (DL0..DL2) where multiple columns map to 1 texel, and stride 1 with full
    // texel footprint coverage on coarse rings (DL3..DL5) so distant islands/mountains never leave 0-height holes!
    const uint32_t colStride = (step * 2.0f > texelBlocks) ? 1u : 2u;
    const float cellSpanW    = step * static_cast<float>(colStride);
    const uint8_t dl         = key.detailLevel;

    for (uint32_t z = 0u; z < lod::kSectionGridDim; z += colStride) {
        const float wz0 = oz + static_cast<float>(z) * step;
        const int ty0   = std::max(0, static_cast<int>(std::floor((wz0 - mClipOriginZ) * invClip)));
        const int ty1   = std::min(static_cast<int>(kHeightClipDim) - 1,
                                   static_cast<int>(std::floor((wz0 + cellSpanW - 0.001f - mClipOriginZ) * invClip)));
        if (ty0 > ty1) continue;
        for (uint32_t x = 0u; x < lod::kSectionGridDim; x += colStride) {
            const uint32_t colIdx  = z * lod::kSectionGridDim + x;
            const uint16_t hBiased = maxH[colIdx];
            if (hBiased == 0u && (!hasColor || topCol[colIdx] == 0u)) continue;
            const float wx0 = ox + static_cast<float>(x) * step;
            const int tx0   = std::max(0, static_cast<int>(std::floor((wx0 - mClipOriginX) * invClip)));
            const int tx1   = std::min(static_cast<int>(kHeightClipDim) - 1,
                                       static_cast<int>(std::floor((wx0 + cellSpanW - 0.001f - mClipOriginX) * invClip)));
            if (tx0 > tx1) continue;
            const uint16_t unorm16 = static_cast<uint16_t>(std::min<uint32_t>(65535u, static_cast<uint32_t>(hBiased) * 64u));
            const uint32_t colVal  = hasColor ? topCol[colIdx] : 0u;
            for (int ty = ty0; ty <= ty1; ++ty) {
                for (int tx = tx0; tx <= tx1; ++tx) {
                    const size_t idx = static_cast<size_t>(ty) * kHeightClipDim + static_cast<size_t>(tx);
                    const uint8_t prevDl = mClipDetailCpu[idx];
                    // Finer detail level always replaces coarse fallback; at equal DL, DL0 live patches or higher peaks win
                    if (dl < prevDl || (dl == prevDl && (dl == 0u || unorm16 >= mHeightClipCpu[idx]))) {
                        mHeightClipCpu[idx] = unorm16;
                        mClipDetailCpu[idx] = dl;
                        if (hasColor && colVal != 0u) {
                            mColorClipCpu[idx] = colVal;
                        }
                        mHeightClipDirty = true;
                    } else if (hasColor && mColorClipCpu[idx] == 0u && colVal != 0u) {
                        mColorClipCpu[idx] = colVal;
                        mHeightClipDirty   = true;
                    }
                }
            }
        }
    }
}

bool HorizonRenderer::UploadHeightClipmapIfDirty(ID3D12GraphicsCommandList* cmdList) noexcept {
    if (!mHeightClipDirty || !mHeightClipTex || !mHeightClipUpload || mMappedHeightClip == nullptr) return false;
    // Throttle incremental 1024x1024 clipmap DMA copies to <=1 every 4 frames for smooth 1% lows during flying,
    // while origin shifts and resets upload immediately.
    if (!mHeightClipOriginShifted && mLastClipUploadFrame != 0ull && (mFrameCounter - mLastClipUploadFrame) < 4ull) {
        return false;
    }
    mHeightClipOriginShifted = false;
    mLastClipUploadFrame     = mFrameCounter;
    const size_t   hBytes = mHeightClipCpu.size() * sizeof(uint16_t);
    const uint64_t slot   = mFrameCounter % kFrameSlots;
    const uint64_t hOff   = slot * static_cast<uint64_t>(hBytes);
    std::memcpy(mMappedHeightClip + hOff, mHeightClipCpu.data(), hBytes);

    const bool doColor = (mColorClipTex && mColorClipUpload && mMappedColorClip != nullptr &&
                          mColorClipCpu.size() == mHeightClipCpu.size());
    const size_t   cBytes = mColorClipCpu.size() * sizeof(uint32_t);
    const uint64_t cOff   = slot * static_cast<uint64_t>(cBytes);
    if (doColor) {
        std::memcpy(mMappedColorClip + cOff, mColorClipCpu.data(), cBytes);
    }

    D3D12_RESOURCE_BARRIER pre[2]{};
    uint32_t nBar = 0u;
    pre[nBar++] = MakeBarrier(mHeightClipTex.Get(), kSharedSrvState, D3D12_RESOURCE_STATE_COPY_DEST);
    if (doColor) pre[nBar++] = MakeBarrier(mColorClipTex.Get(), kSharedSrvState, D3D12_RESOURCE_STATE_COPY_DEST);
    cmdList->ResourceBarrier(nBar, pre);

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource        = mHeightClipTex.Get();
    dst.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0u;

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = mHeightClipUpload.Get();
    src.Type      = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset             = hOff;
    src.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R16_UNORM;
    src.PlacedFootprint.Footprint.Width    = kHeightClipDim;
    src.PlacedFootprint.Footprint.Height   = kHeightClipDim;
    src.PlacedFootprint.Footprint.Depth    = 1u;
    src.PlacedFootprint.Footprint.RowPitch = kHeightClipDim * 2u; // 1024 B (256-byte aligned)
    cmdList->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);

    if (doColor) {
        D3D12_TEXTURE_COPY_LOCATION cdst = dst;
        cdst.pResource = mColorClipTex.Get();
        D3D12_TEXTURE_COPY_LOCATION csrc = src;
        csrc.pResource                          = mColorClipUpload.Get();
        csrc.PlacedFootprint.Offset             = cOff;
        csrc.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
        csrc.PlacedFootprint.Footprint.RowPitch = kHeightClipDim * 4u; // 2048 B (256-byte aligned)
        cmdList->CopyTextureRegion(&cdst, 0u, 0u, 0u, &csrc, nullptr);
    }

    D3D12_RESOURCE_BARRIER post[2]{};
    uint32_t nPost = 0u;
    post[nPost++] = MakeBarrier(mHeightClipTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kSharedSrvState);
    if (doColor) post[nPost++] = MakeBarrier(mColorClipTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kSharedSrvState);
    cmdList->ResourceBarrier(nPost, post);
    mHeightClipDirty = false;
    return true;
}

bool HorizonRenderer::UpdateAndUploadNativeChunkMask(ID3D12GraphicsCommandList* cmdList, float nativeBlocks) noexcept {
    if (!mNativeMaskTex || !mNativeMaskUpload || mMappedNativeMask == nullptr) return false;
    if (mNativeMaskCpu.size() != static_cast<size_t>(kNativeMaskDim) * kNativeMaskDim) {
        mNativeMaskCpu.assign(static_cast<size_t>(kNativeMaskDim) * kNativeMaskDim, 0u);
    }
    const int32_t camCx = static_cast<int32_t>(std::floor(mFrameIn.cameraPos[0] / 16.0f));
    const int32_t camCz = static_cast<int32_t>(std::floor(mFrameIn.cameraPos[2] / 16.0f));
    const bool originMoved = (mLastMaskUploadFrame == 0ull) ||
                             (camCx - 64 != mNativeMaskOriginX) ||
                             (camCz - 64 != mNativeMaskOriginZ);
    // P1.4: Refresh immediately on chunk-border crossing; while stationary, throttle 64 KB mask upload
    // to every 10 frames and QueryLoadedChunkGridV2 (host=969) unload probes to every 30 frames (~0.5s)
    // after initial 120-frame warm-up to eliminate 2-3 ms stationary lodCpuMs spikes.
    const uint64_t uploadInterval = (mFrameCounter < 120ull) ? 4ull : 10ull;
    if (!originMoved && (mFrameCounter - mLastMaskUploadFrame) < uploadInterval) {
        return false;
    }
    const uint64_t probeInterval = (mFrameCounter < 120ull) ? 8ull : 30ull;
    const bool probeUnloadNow = originMoved || ((mFrameCounter - mLastMaskUploadFrame) >= probeInterval) || ((mFrameCounter % probeInterval) < uploadInterval);
    lod::LodManager::Instance().BuildNativeChunkMask(
        mFrameIn.cameraPos, nativeBlocks, probeUnloadNow,
        mNativeMaskOriginX, mNativeMaskOriginZ, mNativeMaskCpu.data()
    );
    mLastMaskUploadFrame = mFrameCounter;

    const size_t   mBytes = mNativeMaskCpu.size() * sizeof(uint32_t); // 65,536 B exact
    const uint64_t slot   = mFrameCounter % kFrameSlots;
    const uint64_t mOff   = slot * static_cast<uint64_t>(mBytes);
    std::memcpy(mMappedNativeMask + mOff, mNativeMaskCpu.data(), mBytes);

    D3D12_RESOURCE_BARRIER pre = MakeBarrier(mNativeMaskTex.Get(), kSharedSrvState, D3D12_RESOURCE_STATE_COPY_DEST);
    cmdList->ResourceBarrier(1u, &pre);

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource        = mNativeMaskTex.Get();
    dst.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0u;

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = mNativeMaskUpload.Get();
    src.Type      = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset             = mOff;
    src.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R32_UINT;
    src.PlacedFootprint.Footprint.Width    = kNativeMaskDim;
    src.PlacedFootprint.Footprint.Height   = kNativeMaskDim;
    src.PlacedFootprint.Footprint.Depth    = 1u;
    src.PlacedFootprint.Footprint.RowPitch = kNativeMaskDim * 4u; // 512 B (multiple of 256 B!)
    cmdList->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);

    D3D12_RESOURCE_BARRIER post = MakeBarrier(mNativeMaskTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kSharedSrvState);
    cmdList->ResourceBarrier(1u, &post);
    return true;
}

bool HorizonRenderer::BuildGpuNativeChunkMask(
    ID3D12Device*                    device,
    ID3D12GraphicsCommandList*       cmdList,
    const BedrockLodRenderContextV1& ctx,
    uint32_t                         slot
) noexcept {
    if (device == nullptr || cmdList == nullptr || ctx.nativeOpaqueDepth == nullptr ||
        !mMaskBuildRootSig || !mMaskClearPso || !mMaskStampPso ||
        !mGpuNativeMaskTex || !mNativeMaskTex || !mSrvHeap || mMappedCb == nullptr) {
        return false;
    }

    // Build exact inverse of Mojang's camera-relative ViewProj that produced nativeOpaqueDepth
    float vRot[16]{};
    std::memcpy(vRot, mFrameIn.viewMatrix, sizeof(vRot));
    vRot[12] = 0.0f; vRot[13] = 0.0f; vRot[14] = 0.0f; vRot[15] = 1.0f;
    float vpNative[16]{};
    Mul4x4RowMajor(vRot, mFrameIn.projMatrixUnjittered, vpNative);
    float invNativeVP[16]{};
    if (!Invert4x4RowMajor(vpNative, invNativeVP)) {
        return false;
    }

    const D3D12_RESOURCE_DESC opqDesc = ctx.nativeOpaqueDepth->GetDesc();
    const uint32_t opqW = static_cast<uint32_t>(opqDesc.Width);
    const uint32_t opqH = opqDesc.Height;
    if (opqW == 0u || opqH == 0u || opqDesc.SampleDesc.Count != 1u) return false;

    ID3D12Resource* trnRes = (ctx.nativeTranslucentDepth != nullptr && ctx.nativeTranslucentDepth != ctx.nativeOpaqueDepth)
        ? ctx.nativeTranslucentDepth
        : ctx.nativeOpaqueDepth;
    const bool hasDistinctTrn = (trnRes != ctx.nativeOpaqueDepth);
    const uint32_t stride = (opqW >= 1280u) ? 2u : 1u;

    const int32_t camCx = static_cast<int32_t>(std::floor(mFrameIn.cameraPos[0] / 16.0f));
    const int32_t camCz = static_cast<int32_t>(std::floor(mFrameIn.cameraPos[2] / 16.0f));
    if (mLastMaskUploadFrame == 0ull) {
        mNativeMaskOriginX = camCx - 64;
        mNativeMaskOriginZ = camCz - 64;
    }

    LodMaskBuildCBData mcb{};
    std::memcpy(mcb.invNativeVP, invNativeVP, sizeof(invNativeVP));
    mcb.camPos[0]           = mFrameIn.cameraPos[0];
    mcb.camPos[1]           = mFrameIn.cameraPos[1];
    mcb.camPos[2]           = mFrameIn.cameraPos[2];
    mcb.camPos[3]           = 0.0f;
    mcb.maskOriginAndCam[0] = mNativeMaskOriginX;
    mcb.maskOriginAndCam[1] = mNativeMaskOriginZ;
    mcb.maskOriginAndCam[2] = camCx;
    mcb.maskOriginAndCam[3] = camCz;
    mcb.dimsAndFlags[0]     = stride;
    mcb.dimsAndFlags[1]     = mFrameIn.depthInverted ? 1u : 0u;
    mcb.dimsAndFlags[2]     = (ctx.d3d12YDown != 0u) ? 1u : 0u;
    mcb.dimsAndFlags[3]     = hasDistinctTrn ? 1u : 0u;

    const uint64_t cbOff = static_cast<uint64_t>(slot) * kCbSlotStride + 768ull;
    std::memcpy(mMappedCb + cbOff, &mcb, sizeof(mcb));

    D3D12_CPU_DESCRIPTOR_HANDLE srvBaseC = mSrvHeap->GetCPUDescriptorHandleForHeapStart();
    srvBaseC.ptr += static_cast<SIZE_T>(slot * kSrvsPerSlot + 8u) * mSrvStep;
    D3D12_GPU_DESCRIPTOR_HANDLE srvBaseG = mSrvHeap->GetGPUDescriptorHandleForHeapStart();
    srvBaseG.ptr += static_cast<UINT64>(slot * kSrvsPerSlot + 8u) * mSrvStep;

    auto mkTex2dSrv = [&](ID3D12Resource* r, DXGI_FORMAT fmt, uint32_t idx) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = srvBaseC;
        h.ptr += static_cast<SIZE_T>(idx) * mSrvStep;
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format                  = fmt;
        d.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels     = 1u;
        device->CreateShaderResourceView(r, &d, h);
    };
    mkTex2dSrv(ctx.nativeOpaqueDepth, ResolveDepthSrvFormat(opqDesc.Format), 0u);
    mkTex2dSrv(trnRes, ResolveDepthSrvFormat(trnRes->GetDesc().Format), 1u);
    mkTex2dSrv(mNativeMaskTex.Get(), DXGI_FORMAT_R32_UINT, 2u);

    D3D12_CPU_DESCRIPTOR_HANDLE uavC = srvBaseC; uavC.ptr += 3u * mSrvStep;
    D3D12_GPU_DESCRIPTOR_HANDLE uavG = srvBaseG; uavG.ptr += 3u * mSrvStep;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavD{};
    uavD.Format        = DXGI_FORMAT_R32_UINT;
    uavD.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(mGpuNativeMaskTex.Get(), nullptr, &uavD, uavC);

    D3D12_RESOURCE_BARRIER toUav = MakeBarrier(mGpuNativeMaskTex.Get(), kSharedSrvState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cmdList->ResourceBarrier(1u, &toUav);

    ID3D12DescriptorHeap* heaps[] = { mSrvHeap.Get() };
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetComputeRootSignature(mMaskBuildRootSig.Get());
    cmdList->SetComputeRootConstantBufferView(0u, mCbUpload->GetGPUVirtualAddress() + cbOff);
    cmdList->SetComputeRootDescriptorTable(1u, srvBaseG);
    cmdList->SetComputeRootDescriptorTable(2u, uavG);

    // 1. Clear 128x128 mask & seed +/-2 chunk 3D near-camera guard
    cmdList->SetPipelineState(mMaskClearPso.Get());
    cmdList->Dispatch(kNativeMaskDim / 8u, kNativeMaskDim / 8u, 1u);

    D3D12_RESOURCE_BARRIER uavBar{};
    uavBar.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uavBar.UAV.pResource = mGpuNativeMaskTex.Get();
    cmdList->ResourceBarrier(1u, &uavBar);

    // 2. Stamp exact rendered (chunkXZ, subY) directly from Minecraft's live hardware depth buffers
    const uint32_t sampW = (opqW + stride - 1u) / stride;
    const uint32_t sampH = (opqH + stride - 1u) / stride;
    cmdList->SetPipelineState(mMaskStampPso.Get());
    cmdList->Dispatch((sampW + 7u) / 8u, (sampH + 7u) / 8u, 1u);

    D3D12_RESOURCE_BARRIER toSrv = MakeBarrier(mGpuNativeMaskTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSharedSrvState);
    cmdList->ResourceBarrier(1u, &toSrv);
    return true;
}

bool HorizonRenderer::RecordLodPasses(
    ID3D12Device*                    device,
    ID3D12GraphicsCommandList*       cmdList,
    const BedrockLodRenderContextV1& ctx,
    BedrockLodOutputsV1&             out,
    bool                             vibrantPtInterop,
    bool*                            outRecordedGpuWork
) noexcept {
    if (outRecordedGpuWork) *outRecordedGpuWork = false;
    out = {};
    out.structSize = sizeof(BedrockLodOutputsV1);
    out.abiVersion = BEDROCK_MOD_INTEROP_ABI_V1;

    const auto cfg = core::SettingsManager::Instance().Snapshot();
    if (!cfg.enabled || device == nullptr || cmdList == nullptr || ctx.outputWidth == 0u || ctx.outputHeight == 0u) {
        return false;
    }

    LARGE_INTEGER tCpu0{}, qpcFreq{};
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&tCpu0);

    std::lock_guard<std::mutex> lock(mMutex);
    if (!mInitialized) {
        if (!InitializeLocked(device, mQueue, mHostVramTierHint)) return false;
    }
    if (!mHasFrameIn) {
        return false;
    }

    const auto activeTier = core::SettingsManager::Instance().ResolveActiveVramTier(mDedicatedVramBytes, mFrameIn.vramTier);
    const bool isLowTier  = (activeTier == core::VramTier::LowVram4GB);
    if (isLowTier != mAllocatedLowVramTier) {
        if (!ReallocateForTier(device, isLowTier)) return false;
    }
    if (!EnsureRenderTargets(device, ctx.outputWidth, ctx.outputHeight)) {
        return false;
    }

    ++mFrameCounter;
    const int  effLodCh   = core::SettingsManager::Instance().EffectiveLodChunks(cfg, activeTier);
    const float targetLodBlocks = static_cast<float>(effLodCh) * 16.0f;

    // Live Variable Render Distance coupling (clean 8-chunk crossfade inside Mojang's loaded perimeter)
    float nativeBlocks = (cfg.nativeDistOverrideChunks > 0)
        ? (static_cast<float>(cfg.nativeDistOverrideChunks) * 16.0f)
        : std::clamp(mFrameIn.detectedNativeRenderDistBlocks, 96.0f, 1024.0f);
    const float fadeWidth = std::clamp(cfg.fadeWidthChunks * 16.0f, 24.0f, 40.0f);
    const float fadeEnd   = std::max(nativeBlocks - 4.0f, 64.0f);
    const float fadeStart = std::max(fadeEnd - fadeWidth, 32.0f);

    // Re-center Tier-2 Heightfield + Color Clipmap if player moved > 256 blocks by shifting existing data
    // (preserves 90%+ of resident mountain/island reflections & distant shadows instead of wiping to zero!)
    if (std::fabs(mFrameIn.cameraPos[0] - (mClipOriginX + mClipSizeBlocks * 0.5f)) > 256.0f ||
        std::fabs(mFrameIn.cameraPos[2] - (mClipOriginZ + mClipSizeBlocks * 0.5f)) > 256.0f) {
        const float newOriginX = std::floor((mFrameIn.cameraPos[0] - mClipSizeBlocks * 0.5f) / 64.0f) * 64.0f;
        const float newOriginZ = std::floor((mFrameIn.cameraPos[2] - mClipSizeBlocks * 0.5f) / 64.0f) * 64.0f;
        const float invClip    = static_cast<float>(kHeightClipDim) / mClipSizeBlocks;
        const int   shiftX     = static_cast<int>(std::lround((newOriginX - mClipOriginX) * invClip));
        const int   shiftZ     = static_cast<int>(std::lround((newOriginZ - mClipOriginZ) * invClip));
        const size_t totalTex  = static_cast<size_t>(kHeightClipDim) * kHeightClipDim;
        if (std::abs(shiftX) < static_cast<int>(kHeightClipDim) && std::abs(shiftZ) < static_cast<int>(kHeightClipDim) &&
            mHeightClipCpu.size() == totalTex && mColorClipCpu.size() == totalTex) {
            if (mClipDetailCpu.size() != totalTex) mClipDetailCpu.assign(totalTex, 255u);
            std::vector<uint16_t> nextH(totalTex, 0u);
            std::vector<uint32_t> nextC(totalTex, 0u);
            std::vector<uint8_t>  nextD(totalTex, 255u);
            const int dim = static_cast<int>(kHeightClipDim);
            for (int y = 0; y < dim; ++y) {
                const int sy = y + shiftZ;
                if (sy < 0 || sy >= dim) continue;
                for (int x = 0; x < dim; ++x) {
                    const int sx = x + shiftX;
                    if (sx < 0 || sx >= dim) continue;
                    const size_t dstIdx = static_cast<size_t>(y) * kHeightClipDim + static_cast<size_t>(x);
                    const size_t srcIdx = static_cast<size_t>(sy) * kHeightClipDim + static_cast<size_t>(sx);
                    nextH[dstIdx] = mHeightClipCpu[srcIdx];
                    nextC[dstIdx] = mColorClipCpu[srcIdx];
                    nextD[dstIdx] = mClipDetailCpu[srcIdx];
                }
            }
            mHeightClipCpu.swap(nextH);
            mColorClipCpu.swap(nextC);
            mClipDetailCpu.swap(nextD);
        } else {
            std::fill(mHeightClipCpu.begin(), mHeightClipCpu.end(), 0u);
            std::fill(mColorClipCpu.begin(), mColorClipCpu.end(), 0u);
            std::fill(mClipDetailCpu.begin(), mClipDetailCpu.end(), 255u);
        }
        mClipOriginX             = newOriginX;
        mClipOriginZ             = newOriginZ;
        mHeightClipDirty         = true;
        mHeightClipOriginShifted = true;
    }

    // Consume pending world-switch / menu-exit arena purge BEFORE UpdateCameraAndBudget so mResidentGpuKeys
    // and mDesiredSections stay 100% synchronized with mArena (drain GPU idle first so in-flight draws never race!).
    if (mPendingArenaClear.exchange(false, std::memory_order_acq_rel) ||
        lod::LodManager::Instance().ConsumePendingArenaClear()) {
        DrainQueueIdle();
        mArena.ClearAllSections();
        lod::LodManager::Instance().ClearResidentGpuKeys();
        std::fill(mHeightClipCpu.begin(), mHeightClipCpu.end(), 0u);
        std::fill(mColorClipCpu.begin(), mColorClipCpu.end(), 0u);
        std::fill(mClipDetailCpu.begin(), mClipDetailCpu.end(), 255u);
        mLastShadowCam[0] = 1e9f; mLastShadowCam[1] = 0.0f; mLastShadowCam[2] = 1e9f;
        mShadowDirty.store(true, std::memory_order_release);
        mHeightClipDirty         = true;
        mHeightClipOriginShifted = true;
        mLastMaskUploadFrame     = 0ull;
        mGpuMaskBuiltThisFrame   = false;
    }

    // Extract horizontal camera forward vector (-Z_view row-major column 2 -> (-view[2], -view[10])) for view-cone priority
    const float camFwdXZ[2]{ -mFrameIn.viewMatrix[2], -mFrameIn.viewMatrix[10] };
    lod::LodManager::Instance().UpdateCameraAndBudget(mFrameIn.cameraPos, camFwdXZ, nativeBlocks, targetLodBlocks, isLowTier);

    // 1. Copy desired sections first so GPU arena eviction & pruning know exact active priorities (0 heap allocs!)
    lod::LodManager::Instance().CopyDesiredSections(mDesiredKeysScratch);
    mDesiredSetScratch.clear();
    if (mDesiredSetScratch.bucket_count() < mDesiredKeysScratch.size() * 2u + 16u) {
        mDesiredSetScratch.reserve(mDesiredKeysScratch.size() * 2u + 16u);
    }
    for (const auto& k : mDesiredKeysScratch) mDesiredSetScratch.insert(k);

    const float fwdLen = std::hypot(camFwdXZ[0], camFwdXZ[1]);
    const ArenaEvictContext evictCtx{
        mFrameIn.cameraPos[0], mFrameIn.cameraPos[2],
        (fwdLen > 1e-4f) ? (camFwdXZ[0] / fwdLen) : 0.0f,
        (fwdLen > 1e-4f) ? (camFwdXZ[1] / fwdLen) : -1.0f,
        nativeBlocks,
        &mDesiredSetScratch
    };

    // 2. Upload bounded batch of ready greedy-meshed sections to GPU Quad Arena (smooth 1% lows: 8/frame on 4GB, 16 on Desktop)
    bool recordedGpuWork = false;
    uint64_t arenaCurFence  = 0ull;
    uint64_t arenaDoneFence = 0ull;
    if (mQueue && mArenaFence) {
        const uint64_t sigVal = ++mArenaFenceVal;
        mQueue->Signal(mArenaFence.Get(), sigVal);
        arenaDoneFence = mArenaFence->GetCompletedValue();
        arenaCurFence  = sigVal + 1ull; // Any work recorded in this frame completes before next frame's Signal(sigVal + 1)!
    }
    mArena.BeginFrame(mFrameCounter, arenaCurFence, arenaDoneFence);
    mArena.PruneUndesiredSections(mFrameCounter, evictCtx);
    lod::LodManager::Instance().DrainReadyUploads(mPendingUploadsScratch, isLowTier ? 8u : 16u);
    for (auto& up : mPendingUploadsScratch) {
        if (mArena.UploadSection(cmdList, up.key, up.quads, mFrameCounter, evictCtx)) {
            recordedGpuWork = true;
            lod::LodManager::Instance().NotifySectionUploaded(up.key);
            SplatSectionHeightmap(up.key, up.maxHeightMap, up.topColorMap);
            const float ox = static_cast<float>(up.key.secX * (64 << up.key.detailLevel));
            const float oz = static_cast<float>(up.key.secZ * (64 << up.key.detailLevel));
            if (std::fabs(ox - mFrameIn.cameraPos[0]) < mShadowRadius + 256.0f &&
                std::fabs(oz - mFrameIn.cameraPos[2]) < mShadowRadius + 256.0f) {
                ++mShadowPendingUploads;
            }
        } else {
            // Re-queue cleanly if per-frame staging cap or 4-frame GPU retirement deferred this tile
            lod::LodManager::Instance().RequeueReadyUpload(std::move(up));
        }
    }
    {
        mEvictedKeysScratch.clear();
        mArena.DrainEvictedKeys(mEvictedKeysScratch);
        for (const auto& ek : mEvictedKeysScratch) {
            lod::LodManager::Instance().NotifySectionEvicted(ek);
        }
    }
    mArena.TransitionForRead(cmdList);
    if (UploadHeightClipmapIfDirty(cmdList)) {
        recordedGpuWork = true;
    }
    if (UpdateAndUploadNativeChunkMask(cmdList, nativeBlocks)) {
        recordedGpuWork = true;
    }
    if (outRecordedGpuWork) {
        *outRecordedGpuWork = recordedGpuWork;
    }

    // 3. Distant-Horizons-style Quadtree Parent-Child Render Fallback (reusing member scratch containers):
    auto floorDiv2 = [](int32_t v) noexcept -> int32_t {
        return (v >= 0) ? (v >> 1) : -(((-v) + 1) >> 1);
    };

    mResidentDesiredScratch.clear();
    mMissingDesiredScratch.clear();
    if (mResidentDesiredScratch.bucket_count() < mDesiredKeysScratch.size() + 32u) {
        mResidentDesiredScratch.reserve(mDesiredKeysScratch.size() + 32u);
    }

    uint32_t reloadedThisFrame = 0u;
    for (const auto& k : mDesiredKeysScratch) {
        if (const auto* sl = mArena.FindSlice(k, mFrameCounter)) {
            mResidentDesiredScratch.emplace(k, sl);
        } else {
            mMissingDesiredScratch.push_back(k);
            if (reloadedThisFrame < 48u) {
                lod::LodManager::Instance().RequestSectionLoad(k);
                ++reloadedThisFrame;
            }
        }
    }

    // Bottom-up coverage propagation (DL0 -> DL5):
    mFullyCoveredScratch.clear();
    if (mFullyCoveredScratch.bucket_count() < mResidentDesiredScratch.size() * 2u + 64u) {
        mFullyCoveredScratch.reserve(mResidentDesiredScratch.size() * 2u + 64u);
    }
    for (const auto& [k, _] : mResidentDesiredScratch) {
        if (k.detailLevel <= 4u) mFullyCoveredScratch.insert(k);
    }
    for (uint8_t pdl = 1u; pdl <= 5u; ++pdl) {
        mCandidateParentsScratch.clear();
        for (const auto& ck : mFullyCoveredScratch) {
            if (ck.detailLevel == static_cast<uint8_t>(pdl - 1u)) {
                mCandidateParentsScratch.insert(lod::SectionKey{ pdl, floorDiv2(ck.secX), floorDiv2(ck.secZ) });
            }
        }
        for (const auto& pk : mCandidateParentsScratch) {
            const int32_t bx = pk.secX * 2;
            const int32_t bz = pk.secZ * 2;
            if (mFullyCoveredScratch.count(lod::SectionKey{ static_cast<uint8_t>(pdl - 1u), bx,     bz     }) &&
                mFullyCoveredScratch.count(lod::SectionKey{ static_cast<uint8_t>(pdl - 1u), bx + 1, bz     }) &&
                mFullyCoveredScratch.count(lod::SectionKey{ static_cast<uint8_t>(pdl - 1u), bx,     bz + 1 }) &&
                mFullyCoveredScratch.count(lod::SectionKey{ static_cast<uint8_t>(pdl - 1u), bx + 1, bz + 1 })) {
                mFullyCoveredScratch.insert(pk);
            }
        }
    }

    auto computeCoveredChildMask = [&](const lod::SectionKey& pk) noexcept -> uint32_t {
        if (pk.detailLevel == 0u) return 0u;
        const uint8_t cdl = static_cast<uint8_t>(pk.detailLevel - 1u);
        const int32_t bx  = pk.secX * 2;
        const int32_t bz  = pk.secZ * 2;
        uint32_t mask = 0u;
        if (mFullyCoveredScratch.count(lod::SectionKey{ cdl, bx,     bz     }) != 0u) mask |= 1u << 0u;
        if (mFullyCoveredScratch.count(lod::SectionKey{ cdl, bx + 1, bz     }) != 0u) mask |= 1u << 1u;
        if (mFullyCoveredScratch.count(lod::SectionKey{ cdl, bx,     bz + 1 }) != 0u) mask |= 1u << 2u;
        if (mFullyCoveredScratch.count(lod::SectionKey{ cdl, bx + 1, bz + 1 }) != 0u) mask |= 1u << 3u;
        return mask;
    };

    mDrawMapScratch.clear();
    if (mDrawMapScratch.bucket_count() < mResidentDesiredScratch.size() + 64u) {
        mDrawMapScratch.reserve(mResidentDesiredScratch.size() + 64u);
    }

    const float maxR_draw  = std::clamp(targetLodBlocks, 256.0f, isLowTier ? 4096.0f : 8192.0f);
    const float dl0WDraw   = isLowTier
        ? std::clamp(192.0f - std::max(0.0f, nativeBlocks - 256.0f) * 0.35f, 128.0f, 192.0f)
        : std::clamp(320.0f - std::max(0.0f, nativeBlocks - 256.0f) * 0.55f, 160.0f, 320.0f);
    const float dl0OutDraw = std::min(maxR_draw, nativeBlocks + dl0WDraw);
    const float dl1OutDraw = std::min(maxR_draw, std::max(768.0f,  dl0OutDraw + 256.0f));
    const float dl2OutDraw = std::min(maxR_draw, std::max(1536.0f, dl1OutDraw + 512.0f));
    const float dl3OutDraw = std::min(maxR_draw, std::max(2560.0f, dl2OutDraw + 1024.0f));
    const float dl3OutSq   = dl3OutDraw * dl3OutDraw;

    for (const auto& [k, sl] : mResidentDesiredScratch) {
        const uint32_t qMask = computeCoveredChildMask(k);
        if (k.detailLevel >= 1u && qMask == 0xFu) continue;
        if (k.detailLevel >= 4u) {
            const float secBlocks = static_cast<float>(lod::kSectionGridDim << k.detailLevel);
            const float minX = static_cast<float>(k.secX) * secBlocks;
            const float maxX = minX + secBlocks;
            const float minZ = static_cast<float>(k.secZ) * secBlocks;
            const float maxZ = minZ + secBlocks;
            const float fx = std::max(std::fabs(minX - mFrameIn.cameraPos[0]), std::fabs(maxX - mFrameIn.cameraPos[0]));
            const float fz = std::max(std::fabs(minZ - mFrameIn.cameraPos[2]), std::fabs(maxZ - mFrameIn.cameraPos[2]));
            if (fx * fx + fz * fz <= dl3OutSq) {
                continue;
            }
            const float nx = std::clamp(mFrameIn.cameraPos[0], minX, maxX) - mFrameIn.cameraPos[0];
            const float nz = std::clamp(mFrameIn.cameraPos[2], minZ, maxZ) - mFrameIn.cameraPos[2];
            mDrawMapScratch.emplace(k, DrawItem{ sl, qMask, (nx * nx + nz * nz) < dl3OutSq });
            continue;
        }
        mDrawMapScratch.emplace(k, DrawItem{ sl, qMask, false });
    }

    const float nearRimSq = (nativeBlocks + 160.0f) * (nativeBlocks + 160.0f);
    for (const auto& mk : mMissingDesiredScratch) {
        const float mkSize  = static_cast<float>(lod::kSectionGridDim << mk.detailLevel);
        const float mkNx = std::clamp(mFrameIn.cameraPos[0], static_cast<float>(mk.secX) * mkSize, static_cast<float>(mk.secX + 1) * mkSize) - mFrameIn.cameraPos[0];
        const float mkNz = std::clamp(mFrameIn.cameraPos[2], static_cast<float>(mk.secZ) * mkSize, static_cast<float>(mk.secZ + 1) * mkSize) - mFrameIn.cameraPos[2];
        const uint8_t maxFallbackDl = ((mkNx * mkNx + mkNz * mkNz) < nearRimSq) ? 1u : 5u;

        int32_t psx = mk.secX;
        int32_t psz = mk.secZ;
        for (uint8_t pdl = static_cast<uint8_t>(mk.detailLevel + 1u); pdl <= maxFallbackDl; ++pdl) {
            psx = floorDiv2(psx);
            psz = floorDiv2(psz);
            const lod::SectionKey pk{ pdl, psx, psz };
            if (const auto* psl = mArena.FindSlice(pk, mFrameCounter)) {
                const uint32_t qMask = computeCoveredChildMask(pk);
                if (qMask == 0xFu) break;
                auto it = mDrawMapScratch.find(pk);
                if (it == mDrawMapScratch.end()) {
                    mDrawMapScratch.emplace(pk, DrawItem{ psl, qMask, true });
                } else {
                    it->second.coveredChildMask = qMask;
                    it->second.isFallback       = true;
                }
                break;
            }
        }
    }

    mDrawListScratch.clear();
    if (mDrawListScratch.capacity() < mDrawMapScratch.size()) {
        mDrawListScratch.reserve(mDrawMapScratch.size());
    }
    for (const auto& [_, item] : mDrawMapScratch) {
        mDrawListScratch.push_back(item);
    }
    auto& drawList = mDrawListScratch;
    // Sort front-to-back by detailLevel (DL0 first -> DL5 last) so hardware Reverse-Z Early-Z rejects
    // any coarse fallback parent pixels beneath resident finer children!
    std::sort(drawList.begin(), drawList.end(), [](const DrawItem& a, const DrawItem& b) {
        if (a.slice->key.detailLevel != b.slice->key.detailLevel) {
            return a.slice->key.detailLevel < b.slice->key.detailLevel;
        }
        return a.slice->quadOffset < b.slice->quadOffset;
    });

    // 3. Smart Amortized Tier-1 Distant Sun Shadow Map check (0.00 ms on steady frames;
    //    relaxed cadence on LowVram4GB to eliminate periodic 1% low shadow-refresh spikes!)
    const uint64_t nowMs = ::GetTickCount64();
    const uint64_t sinceShadowMs = (mLastShadowRefreshMs == 0ull) ? 10000ull : (nowMs - mLastShadowRefreshMs);
    const float camMove = std::hypot(mFrameIn.cameraPos[0] - mLastShadowCam[0], mFrameIn.cameraPos[2] - mLastShadowCam[2]);
    const float sunDot  = mFrameIn.sunDir[0] * mLastShadowSun[0] + mFrameIn.sunDir[1] * mLastShadowSun[1] + mFrameIn.sunDir[2] * mLastShadowSun[2];
    const float shadMoveThresh = isLowTier ? 64.0f : 48.0f;
    const float shadSunDotThr  = isLowTier ? 0.99985f : 0.99994f; // ~1.0 deg on 4GB, ~0.6 deg on Desktop
    const bool uploadCooldownReady = isLowTier
        ? ((mShadowPendingUploads >= 32u && sinceShadowMs >= 1500ull) || (mShadowPendingUploads > 0u && sinceShadowMs >= 2500ull))
        : ((mShadowPendingUploads >= 16u && sinceShadowMs >= 600ull)  || (mShadowPendingUploads > 0u && sinceShadowMs >= 1200ull));
    const bool needShadowUpdate = cfg.enableDistantShadows && (mFrameIn.dimensionId == 0) && !drawList.empty() &&
        (mShadowDirty.load(std::memory_order_acquire) || camMove > shadMoveThresh || sunDot < shadSunDotThr || uploadCooldownReady);

    if (needShadowUpdate) {
        BuildTexelSnappedSunVP(mFrameIn.cameraPos, mFrameIn.sunDir, mShadowRadius, mShadowMapRes, mCachedSunVP);
        mLastShadowCam[0] = mFrameIn.cameraPos[0]; mLastShadowCam[1] = mFrameIn.cameraPos[1]; mLastShadowCam[2] = mFrameIn.cameraPos[2];
        mLastShadowSun[0] = mFrameIn.sunDir[0];    mLastShadowSun[1] = mFrameIn.sunDir[1];    mLastShadowSun[2] = mFrameIn.sunDir[2];
        mShadowDirty.store(false, std::memory_order_release);
        mShadowPendingUploads = 0u;
        mLastShadowRefreshMs  = nowMs;
    }

    // 4. Build GPU-exact live rendered subchunk mask from Minecraft's hardware depth buffers BEFORE PSLodTerrain!
    const uint32_t slot = static_cast<uint32_t>(mFrameCounter % kFrameSlots);
    mGpuMaskBuiltThisFrame = BuildGpuNativeChunkMask(device, cmdList, ctx, slot);
    if (mGpuMaskBuiltThisFrame && outRecordedGpuWork) {
        *outRecordedGpuWork = true;
    }

    // Reverse-Z D32_FLOAT retains sub-mm precision out to 8km at zNear=2m (eliminates corner near-plane amputation!)
    const float zNear = 2.0f;
    const float zFar  = std::max(4096.0f, targetLodBlocks * 1.5f);

    LodFrameCBData cb{};
    BuildReverseZViewProj(mFrameIn, zNear, zFar, cb.viewProj);
    const float effDayScale = vibrantPtInterop
        ? ((mFrameIn.lodRadianceScale > 0.001f) ? mFrameIn.lodRadianceScale : 0.37f)
        : cfg.standaloneExposure;
    const float effNightScale = vibrantPtInterop
        ? ((mFrameIn.nightRadianceScale > 0.001f) ? mFrameIn.nightRadianceScale : 1.0f)
        : cfg.standaloneExposure;
    const float effWaterReflExp = vibrantPtInterop
        ? ((mFrameIn.waterReflExposure > 0.001f) ? mFrameIn.waterReflExposure : 1.0f)
        : cfg.standaloneExposure;
    const float effCloudAlt = (mFrameIn.cloudAltitudeBlocks > 64.0f) ? mFrameIn.cloudAltitudeBlocks : 192.0f;

    std::memcpy(cb.sunViewProj, mCachedSunVP, sizeof(cb.sunViewProj));
    cb.camPos[0] = mFrameIn.cameraPos[0]; cb.camPos[1] = mFrameIn.cameraPos[1]; cb.camPos[2] = mFrameIn.cameraPos[2];
    cb.camPos[3] = effDayScale;
    cb.sunDir[0] = mFrameIn.sunDir[0]; cb.sunDir[1] = mFrameIn.sunDir[1]; cb.sunDir[2] = mFrameIn.sunDir[2]; cb.sunDir[3] = mFrameIn.sunElevationSin;
    cb.sunRadiance[0] = mFrameIn.sunRadiance[0]; cb.sunRadiance[1] = mFrameIn.sunRadiance[1]; cb.sunRadiance[2] = mFrameIn.sunRadiance[2];
    cb.sunRadiance[3] = cfg.distantShadowStrength;
    cb.skyZenith[0]  = mFrameIn.skyZenith[0];  cb.skyZenith[1]  = mFrameIn.skyZenith[1];  cb.skyZenith[2]  = mFrameIn.skyZenith[2];  cb.skyZenith[3]  = mFrameIn.rainLevel;
    cb.skyHorizon[0] = mFrameIn.skyHorizon[0]; cb.skyHorizon[1] = mFrameIn.skyHorizon[1]; cb.skyHorizon[2] = mFrameIn.skyHorizon[2]; cb.skyHorizon[3] = mFrameIn.timeOfDayNorm;
    cb.shadowParams[0]  = mShadowRadius;
    cb.shadowParams[1]  = 1.0f / static_cast<float>(mShadowMapRes);
    cb.shadowParams[2]  = mClipOriginX;
    cb.shadowParams[3]  = mClipOriginZ;
    cb.clipmapParams[0] = mClipSizeBlocks;
    cb.clipmapParams[1] = fadeStart;
    cb.clipmapParams[2] = fadeEnd;
    cb.clipmapParams[3] = targetLodBlocks;
    cb.flagsAndDim[0]   = (cfg.enableDistantShadows ? 1u : 0u) |
                          (vibrantPtInterop ? 2u : 0u) |
                          ((cfg.hideNetherCeiling && mFrameIn.dimensionId == 1) ? 4u : 0u);
    cb.flagsAndDim[1]   = static_cast<uint32_t>(std::max(0, mFrameIn.dimensionId));
    cb.flagsAndDim[2]   = ctx.outputWidth;
    cb.flagsAndDim[3]   = ctx.outputHeight;

    const bool effectiveCloudShadows = cfg.enableCloudShadows &&
        (!vibrantPtInterop || ((mFrameIn.visualFlags & BEDROCK_LOD_VFLAG_CLOUD_SHADOWS) != 0u));
    const bool effectiveWaterRefl = cfg.enableLodWaterReflections &&
        (!vibrantPtInterop || ((mFrameIn.visualFlags & BEDROCK_LOD_VFLAG_WATER_REFLECTIONS) != 0u));
    const float animSec = (mFrameIn.animTimeSec > 0.0f) ? mFrameIn.animTimeSec : (static_cast<float>(mFrameCounter & 0xFFFFFu) * (1.0f / 60.0f));
    const float curvCoeff = cfg.enablePlanetaryCurvature ? (1.8e-5f * cfg.planetaryCurvatureStrength) : 0.0f;
    cb.cloudParams[0]   = mFrameIn.cloudWindOffsetX;
    cb.cloudParams[1]   = mFrameIn.cloudWindOffsetZ;
    cb.cloudParams[2]   = (mFrameIn.cloudScale > 0.05f) ? mFrameIn.cloudScale : 1.0f;
    cb.cloudParams[3]   = std::clamp(mFrameIn.cloudCoverage, 0.0f, 1.0f);
    cb.visualParamsA[0] = animSec;
    cb.visualParamsA[1] = effectiveCloudShadows ? std::clamp(mFrameIn.cloudShadowStrength, 0.0f, 1.0f) : 0.0f;
    cb.visualParamsA[2] = curvCoeff;
    cb.visualParamsA[3] = std::clamp(mFrameIn.biomeHumidity, 0.0f, 1.0f);
    cb.visualFlags[0]   =
        (cfg.enableLodWaterRipples         ? (1u << 0) : 0u) |
        (cfg.enableLodWaterDepthAbsorption ? (1u << 1) : 0u) |
        (cfg.enableProceduralFlora         ? (1u << 2) : 0u) |
        (cfg.enableMicroSurfaceDetail      ? (1u << 3) : 0u) |
        (cfg.enableDistantEmissiveGlow     ? (1u << 4) : 0u) |
        (effectiveCloudShadows             ? (1u << 5) : 0u) |
        (cfg.enablePlanetaryCurvature      ? (1u << 6) : 0u) |
        (((mFrameIn.visualFlags & BEDROCK_LOD_VFLAG_DITHER_TRACER) != 0u) ? (1u << 7) : 0u) |
        (effectiveWaterRefl                ? (1u << 8) : 0u);
    cb.visualFlags[1]      = mPackGrassShiftRgb24;
    cb.visualFlags[2]      = mPackFoliageShiftRgb24;
    cb.visualFlags[3]      = 0u;
    const bool validShadOrigin = (std::fabs(mLastShadowCam[0]) < 1e8f && std::fabs(mLastShadowCam[2]) < 1e8f);
    cb.shadowOrigin[0]     = validShadOrigin ? mLastShadowCam[0] : mFrameIn.cameraPos[0];
    cb.shadowOrigin[1]     = validShadOrigin ? mLastShadowCam[1] : mFrameIn.cameraPos[1];
    cb.shadowOrigin[2]     = validShadOrigin ? mLastShadowCam[2] : mFrameIn.cameraPos[2];
    cb.shadowOrigin[3]     = 0.0f;
    cb.nativeMaskParams[0]   = mNativeMaskOriginX;
    cb.nativeMaskParams[1]   = mNativeMaskOriginZ;
    cb.nativeMaskParams[2]   = static_cast<int32_t>(kNativeMaskDim);
    cb.nativeMaskParams[3]   = mGpuMaskBuiltThisFrame ? 1 : 0;
    cb.interopScaleParams[0] = effDayScale;
    cb.interopScaleParams[1] = effNightScale;
    cb.interopScaleParams[2] = effWaterReflExp;
    cb.interopScaleParams[3] = effCloudAlt;

    const uint64_t cbOff = static_cast<uint64_t>(slot) * kCbSlotStride;
    std::memcpy(mMappedCb + cbOff, &cb, sizeof(cb));
    const D3D12_GPU_VIRTUAL_ADDRESS cbVa = mCbUpload->GetGPUVirtualAddress() + cbOff;

    // Bind cached SRV descriptors (0 CreateShaderResourceView calls on steady frames!)
    if (mBakedSrvEpoch[slot] != mStaticSrvEpoch) {
        BakeStaticSrvsForSlot(device, slot);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = mSrvHeap->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(slot * kSrvsPerSlot) * mSrvStep;

    // Readback GPU timestamp from 4 frames ago (0 stalls!) and write start timestamp for this slot
    if (mTsQueryHeap && mTsReadback && mGpuTsFreq > 0ull) {
        if (mTsSlotValid[slot]) {
            const uint32_t qOff = slot * kTsQueriesPerSlot;
            D3D12_RANGE rr{ static_cast<SIZE_T>(qOff) * sizeof(UINT64), static_cast<SIZE_T>(qOff + kTsQueriesPerSlot) * sizeof(UINT64) };
            void* mappedTs = nullptr;
            if (SUCCEEDED(mTsReadback->Map(0u, &rr, &mappedTs)) && mappedTs != nullptr) {
                const auto* ts = reinterpret_cast<const UINT64*>(mappedTs) + qOff;
                if (ts[1] > ts[0]) {
                    const double sampleMs = static_cast<double>(ts[1] - ts[0]) * 1000.0 / static_cast<double>(mGpuTsFreq);
                    if (sampleMs >= 0.0 && sampleMs < 250.0) {
                        mSmoothedGpuMs = (mSmoothedGpuMs <= 0.001) ? sampleMs : (mSmoothedGpuMs * 0.85 + sampleMs * 0.15);
                    }
                }
                D3D12_RANGE ew{ 0u, 0u };
                mTsReadback->Unmap(0u, &ew);
            }
            mTsSlotValid[slot] = false;
        }
        cmdList->EndQuery(mTsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * kTsQueriesPerSlot + 0u);
    }

    ID3D12DescriptorHeap* heaps[] = { mSrvHeap.Get() };
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetGraphicsRootSignature(mGfxRootSig.Get());
    cmdList->SetGraphicsRootConstantBufferView(0u, cbVa);
    cmdList->SetGraphicsRootDescriptorTable(2u, srvGpu);
    cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // 5. Tier-1 Amortized Shadow Pass (VS-only -> D16_UNORM, exact ortho-box culling)
    uint32_t shadowDraws = 0u;
    double   shadowCpuMs = 0.0;
    if (needShadowUpdate) {
        LARGE_INTEGER sT0{}, sT1{};
        QueryPerformanceCounter(&sT0);
        D3D12_RESOURCE_BARRIER bToDsv = MakeBarrier(mShadowMap.Get(), kSharedSrvState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        cmdList->ResourceBarrier(1u, &bToDsv);

        D3D12_CPU_DESCRIPTOR_HANDLE shadDsv = mDsvHeap->GetCPUDescriptorHandleForHeapStart();
        shadDsv.ptr += mDsvStep;
        cmdList->ClearDepthStencilView(shadDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0u, 0u, nullptr);

        D3D12_VIEWPORT svp{ 0.0f, 0.0f, static_cast<float>(mShadowMapRes), static_cast<float>(mShadowMapRes), 0.0f, 1.0f };
        D3D12_RECT     ssc{ 0, 0, static_cast<LONG>(mShadowMapRes), static_cast<LONG>(mShadowMapRes) };
        cmdList->RSSetViewports(1u, &svp);
        cmdList->RSSetScissorRects(1u, &ssc);
        cmdList->OMSetRenderTargets(0u, nullptr, FALSE, &shadDsv);
        cmdList->SetPipelineState(mShadowPso.Get());

        for (const auto& item : drawList) {
            const auto* sl = item.slice;
            if (sl->quadOffset > 0xFFFFFFu || sl->quadCount == 0u) continue;
            const float halfSec = static_cast<float>(32u * sl->blockStep);
            const float cx = static_cast<float>(sl->originX) + halfSec;
            const float cz = static_cast<float>(sl->originZ) + halfSec;
            if (std::fabs(cx - mFrameIn.cameraPos[0]) > mShadowRadius + halfSec + 128.0f ||
                std::fabs(cz - mFrameIn.cameraPos[2]) > mShadowRadius + halfSec + 128.0f) {
                continue;
            }
            uint32_t rc[4]{
                static_cast<uint32_t>(sl->originX), 0u, static_cast<uint32_t>(sl->originZ),
                (sl->blockStep & 0xFFu) | (sl->quadOffset << 8u)
            };
            cmdList->SetGraphicsRoot32BitConstants(1u, 4u, rc, 0u);
            cmdList->DrawInstanced(sl->quadCount * 6u, 1u, 0u, 0u);
            ++shadowDraws;
        }

        D3D12_RESOURCE_BARRIER bToSrv = MakeBarrier(mShadowMap.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, kSharedSrvState);
        cmdList->ResourceBarrier(1u, &bToSrv);
        QueryPerformanceCounter(&sT1);
        if (qpcFreq.QuadPart > 0) shadowCpuMs = static_cast<double>(sT1.QuadPart - sT0.QuadPart) * 1000.0 / static_cast<double>(qpcFreq.QuadPart);
        if (mLastShadowLogMs == 0ull || (nowMs - mLastShadowLogMs) >= 10000ull) {
            mLastShadowLogMs = nowMs;
            core::LogFormat("INFO", "[HorizonShadow] Tier-1 shadow map refreshed: shadowDraws=%u shadowMs=%.2f res=%ux%u radius=%.0fm",
                            shadowDraws, shadowCpuMs, mShadowMapRes, mShadowMapRes, mShadowRadius);
        }
    }

    // 6. Main Reverse-Z Terrain + Water Pass (2 MRTs: Color + R32F Linear Distance)
    D3D12_RESOURCE_BARRIER toRt[2] = {
        MakeBarrier(mLodColor.Get(),       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
        MakeBarrier(mLodLinearDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)
    };
    cmdList->ResourceBarrier(2u, toRt);

    D3D12_CPU_DESCRIPTOR_HANDLE r0 = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE r1 = r0; r1.ptr += mRtvStep;
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = { r0, r1 };
    D3D12_CPU_DESCRIPTOR_HANDLE mainDsv = mDsvHeap->GetCPUDescriptorHandleForHeapStart();

    const float zero4[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
    cmdList->ClearRenderTargetView(r0, zero4, 0u, nullptr);
    cmdList->ClearRenderTargetView(r1, zero4, 0u, nullptr);
    cmdList->ClearDepthStencilView(mainDsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0u, 0u, nullptr); // Reverse-Z!

    D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(ctx.outputWidth), static_cast<float>(ctx.outputHeight), 0.0f, 1.0f };
    D3D12_RECT     sc{ 0, 0, static_cast<LONG>(ctx.outputWidth), static_cast<LONG>(ctx.outputHeight) };
    cmdList->RSSetViewports(1u, &vp);
    cmdList->RSSetScissorRects(1u, &sc);
    cmdList->OMSetRenderTargets(2u, rtvs, FALSE, &mainDsv);
    cmdList->SetPipelineState(mTerrainPso.Get());

    // Exact 6-plane Gribb-Hartmann Reverse-Z frustum culling + exact per-chunk CPU DL0 skip
    // (never uses an approximate circle -> 0 Realms void moats, 0 wasted draws on fully native-loaded DL0 tiles!)
    FrustumPlane frustum[6]{};
    ExtractReverseZFrustumPlanes(cb.viewProj, frustum);
    const float camX = mFrameIn.cameraPos[0];
    const float camY = mFrameIn.cameraPos[1];
    const float camZ = mFrameIn.cameraPos[2];

    uint32_t terrainDraws   = 0u;
    uint32_t culledSections = 0u;
    uint32_t drawnQuads     = 0u;
    for (const auto& item : drawList) {
        const auto* sl = item.slice;
        if (sl->quadOffset > 0xFFFFFFu || sl->quadCount == 0u) continue;
        const float secSize = static_cast<float>(64u * sl->blockStep);
        const float minX = static_cast<float>(sl->originX) - camX;
        const float maxX = minX + secSize;
        const float minZ = static_cast<float>(sl->originZ) - camZ;
        const float maxZ = minZ + secSize;
        float minY = static_cast<float>(sl->minY) - camY;
        const float maxY = static_cast<float>(sl->maxY) - camY;
        if (curvCoeff > 1e-8f) {
            const float farXAbs = std::max(std::fabs(minX), std::fabs(maxX));
            const float farZAbs = std::max(std::fabs(minZ), std::fabs(maxZ));
            const float farD = std::max(0.0f, std::hypot(farXAbs, farZAbs) - std::max(fadeEnd, 128.0f));
            minY -= farD * farD * curvCoeff;
        }
        if (!AabbIntersectsFrustum(frustum, minX, minY, minZ, maxX, maxY, maxZ)) {
            ++culledSections;
            continue;
        }
        // Pack 4-bit coveredChildMask (bits 0..3) + fallback depth-nudge bit (bit 4) into free root constant rc[1]
        const uint32_t cullAndFallback = (item.coveredChildMask & 0xFu) | (item.isFallback ? 0x10u : 0u);
        uint32_t rc[4]{
            static_cast<uint32_t>(sl->originX), cullAndFallback, static_cast<uint32_t>(sl->originZ),
            (sl->blockStep & 0xFFu) | (sl->quadOffset << 8u)
        };
        cmdList->SetGraphicsRoot32BitConstants(1u, 4u, rc, 0u);
        cmdList->DrawInstanced(sl->quadCount * 6u, 1u, 0u, 0u);
        ++terrainDraws;
        drawnQuads += sl->quadCount;
    }

    D3D12_RESOURCE_BARRIER toSrv[2] = {
        MakeBarrier(mLodColor.Get(),       D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        MakeBarrier(mLodLinearDepth.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
    };
    cmdList->ResourceBarrier(2u, toSrv);

    if (mTsQueryHeap && mTsReadback && mGpuTsFreq > 0ull) {
        const uint32_t qOff = slot * kTsQueriesPerSlot;
        cmdList->EndQuery(mTsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qOff + 1u);
        cmdList->ResolveQueryData(
            mTsQueryHeap.Get(),
            D3D12_QUERY_TYPE_TIMESTAMP,
            qOff,
            kTsQueriesPerSlot,
            mTsReadback.Get(),
            static_cast<UINT64>(qOff) * sizeof(UINT64)
        );
        mTsSlotValid[slot] = true;
    }

    // 7. Fill outputs & update live telemetry
    const float expScale = vibrantPtInterop ? 1.0f : cfg.standaloneExposure;
    out.lodColor         = mLodColor.Get();
    out.lodLinearDepth   = mLodLinearDepth.Get();
    out.fadeStartBlocks  = fadeStart;
    out.fadeEndBlocks    = fadeEnd;
    out.maxLodDistBlocks = targetLodBlocks;
    out.fogColor[0]      = mFrameIn.fogColor[0] * expScale;
    out.fogColor[1]      = mFrameIn.fogColor[1] * expScale;
    out.fogColor[2]      = mFrameIn.fogColor[2] * expScale;
    out.fogDensity          = std::clamp(2.65f / std::max(targetLodBlocks, 512.0f), 0.00035f, 0.00150f) * cfg.fogDensityScale;
    out.hasValidOutput      = !drawList.empty() ? 1u : 0u;
    out.heightClipmapTex    = mHeightClipTex.Get();
    out.colorClipmapTex     = mColorClipTex.Get();
    out.distantShadowMapTex = (cfg.enableDistantShadows && mFrameIn.dimensionId == 0) ? mShadowMap.Get() : nullptr;
    out.clipOriginX         = mClipOriginX;
    out.clipOriginZ         = mClipOriginZ;
    out.clipSizeBlocks      = mClipSizeBlocks;
    out.shadowRadiusBlocks  = mShadowRadius;
    std::memcpy(out.sunViewProj, mCachedSunVP, sizeof(out.sunViewProj));
    out.shadowOrigin[0]     = cb.shadowOrigin[0];
    out.shadowOrigin[1]     = cb.shadowOrigin[1];
    out.shadowOrigin[2]     = cb.shadowOrigin[2];

    LARGE_INTEGER tCpu1{};
    QueryPerformanceCounter(&tCpu1);
    const double cpuMs = (qpcFreq.QuadPart > 0) ? (static_cast<double>(tCpu1.QuadPart - tCpu0.QuadPart) * 1000.0 / static_cast<double>(qpcFreq.QuadPart)) : 0.0;

    uint64_t dedBytes = 0ull; uint32_t dxgiUsed = 0u, dxgiBudg = 0u;
    if ((mFrameCounter & 31ull) == 1ull) {
        QueryCachedDxgiVram(device, dedBytes, dxgiUsed, dxgiBudg);
    }
    auto tel = core::SettingsManager::Instance().Telemetry();
    tel.vramTier              = isLowTier ? 1u : 0u;
    const uint64_t rtBytes    = static_cast<uint64_t>(ctx.outputWidth) * ctx.outputHeight * (mColorFmt == DXGI_FORMAT_R11G11B10_FLOAT ? 12ull : 16ull);
    const uint64_t shadBytes  = static_cast<uint64_t>(mShadowMapRes) * mShadowMapRes * 2ull + static_cast<uint64_t>(kHeightClipDim) * kHeightClipDim * 6ull;
    tel.lodVramUsedMb         = static_cast<uint32_t>((mArena.ArenaBytes() + mArena.StagingBytes() + rtBytes + shadBytes) / (1024ull * 1024ull));
    tel.lodVramCapMb          = isLowTier ? 128u : 384u;
    if (dxgiBudg > 0u) { tel.dxgiLocalUsedMb = dxgiUsed; tel.dxgiLocalBudgetMb = dxgiBudg; }
    tel.activeQuads            = mArena.ActiveQuadCount();
    tel.renderedSections       = terrainDraws;
    tel.totalCandidateSections = static_cast<uint32_t>(drawList.size());
    tel.culledSections         = culledSections;
    tel.cachedSections         = lod::LodManager::Instance().CachedSectionCount();
    tel.cachedGenSections      = lod::LodManager::Instance().CachedGenSectionCount();
    tel.dbQueueDepth           = lod::LodManager::Instance().DbQueueDepth();
    tel.hostGenQueueDepth      = lod::LodManager::Instance().HostGenQueueDepth();
    tel.seederQueueDepth       = lod::LodManager::Instance().SeederQueueDepth();
    tel.seededChunksTotal      = lod::LodManager::Instance().SeededChunksTotal();
    tel.hostApiConnected       = lod::LodManager::Instance().IsHostApiConnected();
    const auto hMeta           = lod::LodManager::Instance().HostWorldMeta();
    tel.hostGenSamplerMask     = hMeta.hasGeneratorSampler;
    tel.hostGeneratorType      = hMeta.generatorType;
    tel.hostWorldSeed          = hMeta.randomSeed;
    std::snprintf(tel.hostWorldName, sizeof(tel.hostWorldName), "%s", hMeta.levelName);
    tel.detectedNativeChunks   = nativeBlocks / 16.0f;
    tel.targetLodChunks        = static_cast<float>(effLodCh);
    tel.gpuTotalMs             = mSmoothedGpuMs;
    tel.rasterMs               = mSmoothedGpuMs;
    tel.cpuSubmitMs            = cpuMs;
    tel.shadowMs               = shadowCpuMs;
    tel.interopWithVibrantPt   = vibrantPtInterop;
    tel.shadowMapUpdatedFrame  = needShadowUpdate;
    tel.activeDimensionId      = mFrameIn.dimensionId;
    tel.mrtW                   = ctx.outputWidth;
    tel.mrtH                   = ctx.outputHeight;
    tel.swapW                  = mSwapW.load(std::memory_order_relaxed);
    tel.swapH                  = mSwapH.load(std::memory_order_relaxed);
    core::SettingsManager::Instance().SetTelemetry(tel);

    if (mLastStatsLogMs == 0ull || (nowMs - mLastStatsLogMs) >= 5000ull) {
        mLastStatsLogMs = nowMs;
        const double vramMbF = static_cast<double>(mArena.ArenaBytes() + mArena.StagingBytes() + rtBytes + shadBytes) / (1024.0 * 1024.0);
        core::LogFormat("INFO", "[HorizonStats] sections=%u/%u(culled=%u) quads=%u drawCalls=%u shadowDraws=%u lodGpuMs=%.2f lodCpuMs=%.2f shadowMs=%.2f lodVramMB=%.1f dxgiVram=%u/%uMB real=%u gen=%u qDb=%u qGen=%u gpuMask=%d(near=%u,host=%d) (mode=%s mrt=%ux%u rNat=%.1fch rLod=%dch tier=%s)",
                        terrainDraws, static_cast<uint32_t>(drawList.size()), culledSections,
                        drawnQuads, terrainDraws + shadowDraws, shadowDraws, mSmoothedGpuMs, cpuMs, shadowCpuMs, vramMbF,
                        tel.dxgiLocalUsedMb, tel.dxgiLocalBudgetMb,
                        tel.cachedSections, tel.cachedGenSections, tel.dbQueueDepth, tel.hostGenQueueDepth,
                        mGpuMaskBuiltThisFrame ? 1 : 0,
                        lod::LodManager::Instance().LastMaskedChunkCount(),
                        lod::LodManager::Instance().LastHostLoadedChunkCount(),
                        vibrantPtInterop ? "interop" : "standalone", ctx.outputWidth, ctx.outputHeight,
                        nativeBlocks / 16.0f, effLodCh, isLowTier ? "LowVram4GB" : "Desktop8GB+");
    }

    return (out.hasValidOutput != 0u);
}

void HorizonRenderer::RecordStandaloneComposite(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource*            deferredHdr,
    D3D12_RESOURCE_STATES      deferredHdrState,
    ID3D12Resource*            nativeDepth,
    D3D12_RESOURCE_STATES      nativeDepthState,
    uint32_t                   width,
    uint32_t                   height
) noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mInitialized || !mCompPso || !mLodColor || !mLodLinearDepth || !deferredHdr || !nativeDepth || width == 0u || height == 0u) {
        return;
    }

    const uint32_t slot = static_cast<uint32_t>(mFrameCounter % kFrameSlots);
    const auto tel = core::SettingsManager::Instance().Telemetry();
    const auto cfg = core::SettingsManager::Instance().Snapshot();
    const float nativeBlocks = tel.detectedNativeChunks * 16.0f;
    const float fadeWidth    = cfg.fadeWidthChunks * 16.0f;
    const float fadeStart    = std::max(32.0f, nativeBlocks - fadeWidth - 8.0f);
    const float fadeEnd      = std::max(fadeStart + 12.0f, nativeBlocks - 8.0f);
    const float maxDist      = tel.targetLodChunks * 16.0f;

    LodCompCBData ccb{};
    ccb.compParams[0] = fadeStart;
    ccb.compParams[1] = fadeEnd;
    ccb.compParams[2] = maxDist;
    ccb.compParams[3] = std::clamp(2.65f / std::max(maxDist, 512.0f), 0.00035f, 0.00150f) * cfg.fogDensityScale;
    ccb.fogColor[0]   = mFrameIn.fogColor[0] * cfg.standaloneExposure;
    ccb.fogColor[1]   = mFrameIn.fogColor[1] * cfg.standaloneExposure;
    ccb.fogColor[2]   = mFrameIn.fogColor[2] * cfg.standaloneExposure;
    ccb.fogColor[3]   = mFrameIn.nearPlane;
    ccb.sizes[0]      = width;
    ccb.sizes[1]      = height;
    ccb.sizes[2]      = mFrameIn.depthInverted;
    std::memcpy(&ccb.sizes[3], &mFrameIn.farPlane, sizeof(uint32_t));

    const uint64_t cbOff = static_cast<uint64_t>(slot) * kCbSlotStride + 512ull;
    std::memcpy(mMappedCb + cbOff, &ccb, sizeof(ccb));

    D3D12_CPU_DESCRIPTOR_HANDLE baseC = mSrvHeap->GetCPUDescriptorHandleForHeapStart();
    baseC.ptr += static_cast<SIZE_T>(slot * kSrvsPerSlot + 5u) * mSrvStep;
    D3D12_GPU_DESCRIPTOR_HANDLE baseG = mSrvHeap->GetGPUDescriptorHandleForHeapStart();
    baseG.ptr += static_cast<UINT64>(slot * kSrvsPerSlot + 5u) * mSrvStep;

    auto mkTexSrv = [&](ID3D12Resource* r, DXGI_FORMAT fmt, uint32_t idx) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = baseC; h.ptr += static_cast<SIZE_T>(idx) * mSrvStep;
        D3D12_SHADER_RESOURCE_VIEW_DESC d{}; d.Format = fmt; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels = 1u;
        mDevice->CreateShaderResourceView(r, &d, h);
    };
    mkTexSrv(mLodColor.Get(), mColorFmt, 0u);
    mkTexSrv(mLodLinearDepth.Get(), DXGI_FORMAT_R32_FLOAT, 1u);
    const DXGI_FORMAT ndRaw = nativeDepth->GetDesc().Format;
    DXGI_FORMAT ndFmt = DXGI_FORMAT_R32_FLOAT;
    if (ndRaw == DXGI_FORMAT_R24G8_TYPELESS || ndRaw == DXGI_FORMAT_D24_UNORM_S8_UINT) ndFmt = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    else if (ndRaw == DXGI_FORMAT_R32G8X24_TYPELESS || ndRaw == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) ndFmt = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    else if (ndRaw == DXGI_FORMAT_R16_TYPELESS || ndRaw == DXGI_FORMAT_D16_UNORM) ndFmt = DXGI_FORMAT_R16_UNORM;
    mkTexSrv(nativeDepth, ndFmt, 2u);

    D3D12_CPU_DESCRIPTOR_HANDLE compRtv = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
    compRtv.ptr += 2u * mRtvStep;
    D3D12_RENDER_TARGET_VIEW_DESC rtvD{};
    rtvD.Format        = deferredHdr->GetDesc().Format;
    rtvD.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    mDevice->CreateRenderTargetView(deferredHdr, &rtvD, compRtv);

    // Transition mLodColor/mLodLinearDepth -> PIXEL_SHADER_RESOURCE, nativeDepth -> PIXEL_SHADER_RESOURCE, deferredHdr -> RENDER_TARGET
    D3D12_RESOURCE_BARRIER pre[4]{};
    uint32_t pn = 0u;
    pre[pn++] = MakeBarrier(mLodColor.Get(),       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    pre[pn++] = MakeBarrier(mLodLinearDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (deferredHdrState != D3D12_RESOURCE_STATE_RENDER_TARGET)
        pre[pn++] = MakeBarrier(deferredHdr, deferredHdrState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (nativeDepthState != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
        pre[pn++] = MakeBarrier(nativeDepth, nativeDepthState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cmdList->ResourceBarrier(pn, pre);

    D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f };
    D3D12_RECT     sc{ 0, 0, static_cast<LONG>(width), static_cast<LONG>(height) };
    cmdList->RSSetViewports(1u, &vp);
    cmdList->RSSetScissorRects(1u, &sc);
    cmdList->OMSetRenderTargets(1u, &compRtv, FALSE, nullptr);

    ID3D12DescriptorHeap* heaps[] = { mSrvHeap.Get() };
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetGraphicsRootSignature(mCompRootSig.Get());
    cmdList->SetGraphicsRootConstantBufferView(0u, mCbUpload->GetGPUVirtualAddress() + cbOff);
    cmdList->SetGraphicsRootDescriptorTable(1u, baseG);
    cmdList->SetPipelineState(mCompPso.Get());
    cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmdList->DrawInstanced(3u, 1u, 0u, 0u);

    for (uint32_t i = 0u; i < pn; ++i) std::swap(pre[i].Transition.StateBefore, pre[i].Transition.StateAfter);
    cmdList->ResourceBarrier(pn, pre);
}

void HorizonRenderer::DrawSettingsUi(const BedrockLodUiApiV1* ui) noexcept {
    if (ui == nullptr || ui->abiVersion != BEDROCK_MOD_INTEROP_ABI_V1) return;

    auto s       = core::SettingsManager::Instance().Snapshot();
    auto tel     = core::SettingsManager::Instance().Telemetry();
    const auto sm = core::SettingsManager::Instance().GetStandaloneModeInfo();
    bool changed = false;

    auto fmtShortName = [](uint32_t fmt) noexcept -> const char* {
        switch (static_cast<DXGI_FORMAT>(fmt)) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:          return "RGBA8_UNORM";
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:     return "RGBA8_SRGB";
        case DXGI_FORMAT_B8G8R8A8_UNORM:          return "BGRA8_UNORM";
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:     return "BGRA8_SRGB";
        case DXGI_FORMAT_R10G10B10A2_UNORM:       return "RGB10A2_UNORM";
        case DXGI_FORMAT_R11G11B10_FLOAT:         return "R11G11B10_FLOAT";
        case DXGI_FORMAT_R16G16B16A16_FLOAT:      return "RGBA16_FLOAT";
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:          return "D24S8";
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:            return "D32F";
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:       return "D32S8";
        default:                                  return "AUTO";
        }
    };

    const char* modeLabel = "Standalone Vibrant Visuals";
    if (tel.interopWithVibrantPt) {
        modeLabel = "VibrantPT C-ABI Interop";
    } else if (sm.pipelineMode == core::StandalonePipelineMode::SimpleFancy) {
        modeLabel = "Standalone Simple/Fancy Forward";
    } else if (sm.pipelineMode == core::StandalonePipelineMode::VibrantVisuals) {
        modeLabel = "Standalone Vibrant Visuals";
    } else {
        modeLabel = "Standalone (Detecting Pipeline)";
    }
    const char* tierLabel = s.handheld15W
        ? "Handheld15W (64MB / 1024 D16)"
        : (tel.vramTier ? "LowVram4GB (RTX 3050)" : "Desktop 8GB+");

    char hdrBuf[256]{};
    std::snprintf(hdrBuf, sizeof(hdrBuf), "Mode: %s  |  Tier: %s  |  Dim: %d",
                  modeLabel, tierLabel, tel.activeDimensionId);
    ui->TextColored(0.45f, 0.85f, 1.0f, 1.0f, hdrBuf);
    if (!tel.interopWithVibrantPt && sm.pipelineMode != core::StandalonePipelineMode::None) {
        char pipeBuf[256]{};
        std::snprintf(pipeBuf, sizeof(pipeBuf), "Splice Target: %s + %s (%ux%u)%s",
                      fmtShortName(sm.colorFormat), fmtShortName(sm.depthFormat),
                      sm.targetW, sm.targetH,
                      sm.runningUnderWine ? "  [WineGDK / vkd3d-proton]" : "");
        ui->TextDisabled(pipeBuf);
    }
    if (sm.handheldSuggested && !s.handheld15W) {
        ui->TextColored(1.0f, 0.82f, 0.30f, 1.0f,
                        "Wine/RADV Handheld detected: enable Handheld15W Preset below for 15W/60fps budget.");
    }
    if (!tel.interopWithVibrantPt && tel.swapW > 0u && tel.mrtW > 0u && (tel.mrtW < tel.swapW || tel.mrtH < tel.swapH)) {
        char resWarn[224]{};
        std::snprintf(resWarn, sizeof(resWarn),
                      "Output: %ux%u -> %ux%u (Set Bedrock Resolution to 100%% for Native %s)",
                      tel.mrtW, tel.mrtH, tel.swapW, tel.swapH, (tel.swapH >= 2160u) ? "4K" : "Resolution");
        ui->TextColored(1.0f, 0.78f, 0.25f, 1.0f, resWarn);
    }

    char vramBuf[160]{};
    std::snprintf(vramBuf, sizeof(vramBuf), "BedrockLOD VRAM: %u / %u MB  |  DXGI Local: %u / %u MB",
                  tel.lodVramUsedMb, tel.lodVramCapMb, tel.dxgiLocalUsedMb, tel.dxgiLocalBudgetMb);
    const float vFrac = (tel.lodVramCapMb > 0u) ? std::clamp(static_cast<float>(tel.lodVramUsedMb) / static_cast<float>(tel.lodVramCapMb), 0.0f, 1.0f) : 0.0f;
    ui->ProgressBar(vFrac, vramBuf);

    char statBuf[256]{};
    std::snprintf(statBuf, sizeof(statBuf),
                  "Quads: %u  |  Sections: %u rendered (real=%u gen=%u)  |  R_native: %.1fch -> R_lod: %.0fch",
                  tel.activeQuads, tel.renderedSections, tel.cachedSections, tel.cachedGenSections,
                  tel.detectedNativeChunks, tel.targetLodChunks);
    ui->Text(statBuf);

    char hostBuf[224]{};
    const char* hostModeStr = "Off";
    if (!tel.hostApiConnected) {
        hostModeStr = "Not Loaded (BedrockInjector.dll)";
    } else if (!s.enableHostWorldGen) {
        hostModeStr = "Disabled";
    } else if (tel.activeDimensionId == 1 && (tel.hostGenSamplerMask & BEDROCK_HOST_SAMPLER_NETHER) != 0u) {
        hostModeStr = "ACTIVE (Bedrock 1:1 Nether 3D)";
    } else if (tel.activeDimensionId == 2 && (tel.hostGenSamplerMask & BEDROCK_HOST_SAMPLER_END) != 0u) {
        hostModeStr = "ACTIVE (Bedrock 1:1 The End 3D)";
    } else if ((tel.hostGenSamplerMask & BEDROCK_HOST_SAMPLER_FLAT) != 0u) {
        hostModeStr = "ACTIVE (Bedrock 1:1 Flat)";
    } else if ((tel.hostGenSamplerMask & BEDROCK_HOST_SAMPLER_OVERWORLD) != 0u) {
        hostModeStr = ((tel.hostGenSamplerMask & BEDROCK_HOST_SAMPLER_3D_EXACT) != 0u)
            ? "ACTIVE (Bedrock 1:1 Overworld 3D)"
            : "ACTIVE (Bedrock 1:1 Overworld)";
    } else {
        hostModeStr = "Standby (Metadata Only)";
    }
    std::snprintf(hostBuf, sizeof(hostBuf),
                  "HostGen: %s  |  Seed: %lld",
                  hostModeStr, static_cast<long long>(tel.hostWorldSeed));
    ui->TextColored(((tel.hostGenSamplerMask != 0u) && s.enableHostWorldGen) ? 0.45f : 0.75f,
                    ((tel.hostGenSamplerMask != 0u) && s.enableHostWorldGen) ? 0.95f : 0.75f,
                    0.55f, 1.0f, hostBuf);

    char perfBuf[256]{};
    std::snprintf(perfBuf, sizeof(perfBuf),
                  "GPU: %.2f ms  |  CPU: %.2f ms  |  Culled: %u/%u  |  Queues: db=%u gen=%u seeder=%u",
                  tel.gpuTotalMs, tel.cpuSubmitMs, tel.culledSections, tel.totalCandidateSections,
                  tel.dbQueueDepth, tel.hostGenQueueDepth, tel.seederQueueDepth);
    ui->TextDisabled(perfBuf);
    ui->Separator();

    int en = s.enabled ? 1 : 0;
    if (ui->Checkbox("Enable BedrockLOD Horizon Rendering", &en)) { s.enabled = (en != 0); changed = true; }

    int lodCh = (s.lodRenderDistanceChunks > 0) ? s.lodRenderDistanceChunks : static_cast<int>(tel.targetLodChunks);
    if (ui->SliderInt("LOD Render Distance (Chunks)", &lodCh, 32, 512)) {
        s.lodRenderDistanceChunks = lodCh;
        changed = true;
    }

    int natOv = s.nativeDistOverrideChunks;
    if (ui->SliderInt("Native Render Distance Override (0=Auto)", &natOv, 0, 64)) {
        s.nativeDistOverrideChunks = (natOv > 0 && natOv < 6) ? 6 : natOv;
        changed = true;
    }

    int shOn = s.enableDistantShadows ? 1 : 0;
    if (ui->Checkbox("Distant Simple Shadows (2-Tier PCF + Heightfield)", &shOn)) {
        s.enableDistantShadows = (shOn != 0);
        mShadowDirty.store(true, std::memory_order_release);
        changed = true;
    }
    if (s.enableDistantShadows) {
        if (ui->SliderFloat("Distant Shadow Strength", &s.distantShadowStrength, 0.0f, 1.0f, "%.2f")) changed = true;
    }
    if (ui->SliderFloat("Horizon Fog Density", &s.fogDensityScale, 0.0f, 2.5f, "%.2f")) changed = true;
    if (ui->SliderFloat("Seam Crossfade Width (Chunks)", &s.fadeWidthChunks, 0.5f, 4.0f, "%.2f")) changed = true;
    if (!tel.interopWithVibrantPt) {
        if (ui->SliderFloat("Standalone Exposure", &s.standaloneExposure, 0.05f, 1.50f, "%.2f")) changed = true;
    }

    int bgSeed = s.enableBackgroundSeeder ? 1 : 0;
    if (ui->Checkbox("Live-Safe Background LevelDB Seeder", &bgSeed)) { s.enableBackgroundSeeder = (bgSeed != 0); changed = true; }

    int hostWg = s.enableHostWorldGen ? 1 : 0;
    if (ui->Checkbox("Bedrock 1:1 Host WorldGen (All Dimensions)", &hostWg)) {
        s.enableHostWorldGen = (hostWg != 0);
        changed = true;
    }

    int hideCeil = s.hideNetherCeiling ? 1 : 0;
    if (ui->Checkbox("Hide Nether Ceiling (Open Cavern View)", &hideCeil)) {
        s.hideNetherCeiling = (hideCeil != 0);
        changed = true;
    }

    int sim4 = s.simulate4GbLaptopMode ? 1 : 0;
    if (ui->Checkbox("4 GB Laptop Simulation Mode (RTX 3050 Tier)", &sim4)) {
        s.simulate4GbLaptopMode = (sim4 != 0);
        changed = true;
    }

    int hh15 = s.handheld15W ? 1 : 0;
    if (ui->Checkbox("Handheld15W Steam Deck Preset (128ch, 64MB Arena, 1024 D16)", &hh15)) {
        if (hh15 != 0) {
            core::ApplyHandheld15WPreset(s);
            mShadowDirty.store(true, std::memory_order_release);
        } else {
            s.handheld15W = false;
        }
        changed = true;
    }
    if (sm.runningUnderWine || sm.isRadvOrDeck || s.handheld15W) {
        ui->TextDisabled("Gamepad Chord: LB + RB + Start (or Back) toggles BedrockLOD menu");
    }

    const bool hasCollapse = (ui->structSize >= sizeof(BedrockLodUiApiV1)) && (ui->CollapsingHeader != nullptr);
    const bool showVisAtmo = hasCollapse ? (ui->CollapsingHeader("Visuals & Atmosphere") != 0) : true;
    if (!hasCollapse) {
        ui->Separator();
        ui->TextColored(0.55f, 0.85f, 1.0f, 1.0f, "Visuals & Atmosphere");
    }
    if (showVisAtmo) {
        int wr = s.enableLodWaterRipples ? 1 : 0;
        if (ui->Checkbox("Animated LOD Water Ripples", &wr)) { s.enableLodWaterRipples = (wr != 0); changed = true; }
        int wd = s.enableLodWaterDepthAbsorption ? 1 : 0;
        if (ui->Checkbox("Water Depth Absorption & Shoreline Sparkle", &wd)) { s.enableLodWaterDepthAbsorption = (wd != 0); changed = true; }
        int wref = s.enableLodWaterReflections ? 1 : 0;
        if (ui->Checkbox("LOD Water Terrain & Cloud Reflections", &wref)) { s.enableLodWaterReflections = (wref != 0); changed = true; }
        int pf = s.enableProceduralFlora ? 1 : 0;
        if (ui->Checkbox("Procedural Grass Sheen & Biome Wildflowers", &pf)) { s.enableProceduralFlora = (pf != 0); changed = true; }
        int md = s.enableMicroSurfaceDetail ? 1 : 0;
        if (ui->Checkbox("Micro Surface Detail (Strata, Sand, Snow, Canopy)", &md)) { s.enableMicroSurfaceDetail = (md != 0); changed = true; }
        int gt = s.enableGeneratedTrees ? 1 : 0;
        if (ui->Checkbox("Species-Accurate Generated Trees (Overworld)", &gt)) { s.enableGeneratedTrees = (gt != 0); changed = true; }
        int df = s.enableDimensionFlora ? 1 : 0;
        if (ui->Checkbox("Dimension Flora (Nether Fungi/Basalt & End Chorus)", &df)) { s.enableDimensionFlora = (df != 0); changed = true; }
        int eg = s.enableDistantEmissiveGlow ? 1 : 0;
        if (ui->Checkbox("Distant Emissive Night Glow", &eg)) { s.enableDistantEmissiveGlow = (eg != 0); changed = true; }
        int cs = s.enableCloudShadows ? 1 : 0;
        if (ui->Checkbox("Synchronized Cloud Shadows on Horizon", &cs)) { s.enableCloudShadows = (cs != 0); changed = true; }
        int pc = s.enablePlanetaryCurvature ? 1 : 0;
        if (ui->Checkbox("Planetary Horizon Curvature (Optional)", &pc)) { s.enablePlanetaryCurvature = (pc != 0); changed = true; }
        if (s.enablePlanetaryCurvature) {
            if (ui->SliderFloat("Curvature Strength", &s.planetaryCurvatureStrength, 0.0f, 3.0f, "%.2f")) changed = true;
        }
    }

    if (ui->Button("Refresh Shadows")) { mShadowDirty.store(true, std::memory_order_release); }
    ui->SameLine();
    if (ui->Button("Reload World Cache")) { OnWorldReset(tel.activeDimensionId); }
    ui->SameLine();
    if (ui->Button("Clear Generated Cache")) { lod::LodManager::Instance().ClearGeneratedCache(); }

    if (changed) {
        core::SettingsManager::Instance().Update(s, true);
    }
}

} // namespace bedrocklod::render
