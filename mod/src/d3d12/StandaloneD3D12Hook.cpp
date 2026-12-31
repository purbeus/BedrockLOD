#include "d3d12/StandaloneD3D12Hook.h"
#include "bedrock/WorldHook.h"
#include "core/LogDir.h"
#include "core/Logger.h"
#include "core/Settings.h"
#include "render/HorizonRenderer.h"
#include "render/StandaloneOverlay.h"

#include "lod/LodCompositeVSDXIL.h"
#include "lod/LodCompositePSDXIL.h"
#include "lod/LodCompositeMsaaPSDXIL.h"

#include <MinHook.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <wrl/client.h>

namespace bedrocklod::d3d12 {
namespace {

thread_local int g_InternalDepth = 0;
struct ScopedInternal {
    ScopedInternal() noexcept { ++g_InternalDepth; }
    ~ScopedInternal() noexcept { --g_InternalDepth; }
};

struct RtvEntry {
    ID3D12Resource* res     = nullptr;
    DXGI_FORMAT     viewFmt = DXGI_FORMAT_UNKNOWN;
};

struct DsvEntry {
    ID3D12Resource* res     = nullptr;
    DXGI_FORMAT     viewFmt = DXGI_FORMAT_UNKNOWN;
};

struct SimpleListStates {
    D3D12_RESOURCE_STATES colorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_STATES depthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    bool                  hasColor   = false;
    bool                  hasDepth   = false;
};

struct alignas(16) SfLodCompCBData {
    float    compParams[4]; // x=fadeStartBlocks, y=fadeEndBlocks, z=maxLodDistBlocks, w=fogDensity
    float    fogColor[4];   // rgb=linear fogColor, a=nearPlane
    uint32_t sizes[4];      // x=width, y=height, z=depthInverted, w=farPlaneAsUint
};

// Dynamic XInput structs (zero static xinput1_4.dll PE import!)
struct DynamicXInputGamepad {
    WORD  wButtons;
    BYTE  bLeftTrigger;
    BYTE  bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};
struct DynamicXInputState {
    DWORD                dwPacketNumber;
    DynamicXInputGamepad Gamepad;
};
using FnXInputGetState = DWORD(WINAPI*)(DWORD, DynamicXInputState*);

std::mutex g_Mutex;
ID3D12Device*       g_Device = nullptr;
ID3D12CommandQueue* g_Queue  = nullptr;
UINT                g_RtvStep = 0u;

// Tracked Vibrant Visuals targets for CMD[70] HDR splice (handles e.g. 2560x1440 MRT on 3840x2160 swapchain)
ID3D12Resource*            g_DeferredHdr         = nullptr; // R11G11B10_FLOAT
ID3D12Resource*            g_OpaqueDepth         = nullptr; // Locked strictly from 1st 3-MRT G-Buffer pass (never translucent/handDepth!)
ID3D12Resource*            g_TranslucentDepth    = nullptr; // 2nd 3-MRT G-Buffer pass (water/glass depth)
ID3D12GraphicsCommandList* g_FirstForwardHdrList = nullptr;
uint32_t                   g_TargetW             = 0u;
uint32_t                   g_TargetH             = 0u;
uint32_t                   g_SwapW               = 0u;
uint32_t                   g_SwapH               = 0u;
uint32_t                   g_FrameIndex          = 0u;
ID3D12Resource*            g_LastLoggedHdr       = nullptr;
ID3D12Resource*            g_LastLoggedDepth     = nullptr;
uint32_t                   g_LastLoggedW         = 0u;
uint32_t                   g_LastLoggedH         = 0u;
bool                       g_LoggedFirstSplice   = false;
bool                       g_GbufSeenThisFrame   = false;
bool                       g_HdrSeenThisFrame    = false;

// Tracked Simple & Fancy forward-rendering targets (used ONLY when Vibrant Visuals 3-MRT G-Buffer is absent)
ID3D12Resource*            g_SimpleColor            = nullptr;
ID3D12Resource*            g_SimpleDepth            = nullptr;
DXGI_FORMAT                g_SimpleColorFmt         = DXGI_FORMAT_UNKNOWN;
DXGI_FORMAT                g_SimpleDepthFmt         = DXGI_FORMAT_UNKNOWN;
uint32_t                   g_SimpleW                = 0u;
uint32_t                   g_SimpleH                = 0u;
bool                       g_SimpleExactSwap        = false;
bool                       g_SimpleSeenThisFrame    = false;
bool                       g_SimpleHandClearSeen    = false;
bool                       g_SimpleMidListHandClear = false;
uint32_t                   g_SimpleSceneBindCount   = 0u;
ID3D12GraphicsCommandList* g_SimpleLastSceneList    = nullptr;
ID3D12GraphicsCommandList* g_SimplePrevSceneList    = nullptr;
ID3D12GraphicsCommandList* g_SimpleFirstHudList     = nullptr;
ID3D12Resource*            g_LastLoggedSfColor      = nullptr;
ID3D12Resource*            g_LastLoggedSfDepth      = nullptr;
uint32_t                   g_LastLoggedSfW          = 0u;
uint32_t                   g_LastLoggedSfH          = 0u;
bool                       g_LoggedFirstSfSplice    = false;
bool                       g_WarnedDenySrvDepth     = false;

static constexpr uint32_t                         kSpliceSlots = 4u;
Microsoft::WRL::ComPtr<ID3D12CommandAllocator>    g_SpliceAlloc[kSpliceSlots];
Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> g_SpliceList[kSpliceSlots];
Microsoft::WRL::ComPtr<ID3D12Fence>               g_SpliceFence;
HANDLE                                            g_SpliceEvent = nullptr;
uint64_t                                          g_SpliceFenceVal[kSpliceSlots]{};
uint64_t                                          g_NextFenceVal = 0ull;
bool                                              g_SplicedThisFrame = false;

// Format+MSAA-matched Simple/Fancy composite pipeline resources (supports RGBA8_UNORM/SRGB, BGRA8, R10G10B10A2, RGBA16F at 1x..16x MSAA)
Microsoft::WRL::ComPtr<ID3D12RootSignature>                                    g_SfCompRootSig;
std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID3D12PipelineState>>      g_SfCompPsos;
Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>                                   g_SfSrvHeap;
Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>                                   g_SfRtvHeap;
Microsoft::WRL::ComPtr<ID3D12Resource>                                         g_SfCbUpload;
uint8_t*                                                                       g_SfMappedCb = nullptr;
UINT                                                                           g_SfSrvStep  = 0u;

std::unordered_map<SIZE_T, RtvEntry>                                  g_RtvMap;
std::unordered_map<SIZE_T, DsvEntry>                                  g_DsvMap;
std::unordered_map<ID3D12Resource*, DXGI_FORMAT>                      g_PromotedDepthOrigFmt;
std::unordered_map<ID3D12Resource*, float>                            g_DepthClearVal;
std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES>            g_ResStates;
std::unordered_map<ID3D12GraphicsCommandList*, D3D12_RESOURCE_STATES> g_HdrStateBeforeList;
std::unordered_map<ID3D12GraphicsCommandList*, D3D12_RESOURCE_STATES> g_DepthStateBeforeList;
std::unordered_map<ID3D12GraphicsCommandList*, SimpleListStates>      g_SimpleResStateAfterList;
std::unordered_set<ID3D12GraphicsCommandList*>                        g_SimpleSceneLists;
std::unordered_set<ID3D12GraphicsCommandList*>                        g_SimpleStopLists;

std::atomic<bool> g_FactoryHooked{ false }, g_DeviceHooked{ false }, g_QueueHooked{ false }, g_ListHooked{ false }, g_SwapHooked{ false };

// Gamepad chord state (LB + RB + Start/Back -> toggle F9 overlay)
FnXInputGetState g_XInputGetState     = nullptr;
bool             g_XInputProbed       = false;
bool             g_ChordWasDown       = false;
uint64_t         g_LastChordPollMs    = 0ull;
uint64_t         g_LastChordToggleMs  = 0ull;

using FnD3D12CreateDevice         = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using FnCreateDXGIFactory2        = HRESULT(WINAPI*)(UINT, REFIID, void**);
using FnCreateSwapChainForCoreWnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
using FnCreateSwapChainForHwnd    = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using FnCreateCmdList             = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
using FnCreateRtv                 = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using FnCreateDsv                 = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using FnCopyDescSimple            = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using FnCreateCommittedRes        = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using FnCreatePlacedRes           = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using FnResourceBarrier           = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
using FnOMSetRT                   = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using FnClearDsv                  = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
using FnExecLists                 = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using FnPresent                   = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using FnResizeBuffers             = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using FnResizeBuffers1            = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);

FnD3D12CreateDevice         g_OrigCreateDevice       = nullptr;
FnCreateDXGIFactory2        g_OrigCreateFactory2     = nullptr;
FnCreateSwapChainForCoreWnd g_OrigCreateScCore       = nullptr;
FnCreateSwapChainForHwnd    g_OrigCreateScHwnd       = nullptr;
FnCreateCmdList             g_OrigCreateCmdList      = nullptr;
FnCreateRtv                 g_OrigCreateRtv          = nullptr;
FnCreateDsv                 g_OrigCreateDsv          = nullptr;
FnCopyDescSimple            g_OrigCopyDescSimple     = nullptr;
FnCreateCommittedRes        g_OrigCreateCommittedRes = nullptr;
FnCreatePlacedRes           g_OrigCreatePlacedRes    = nullptr;
FnResourceBarrier           g_OrigResBarrier         = nullptr;
FnOMSetRT                   g_OrigOMSetRT            = nullptr;
FnClearDsv                  g_OrigClearDsv           = nullptr;
FnExecLists                 g_OrigExecLists          = nullptr;
FnPresent                   g_OrigPresent            = nullptr;
FnResizeBuffers             g_OrigResizeBuffers      = nullptr;
FnResizeBuffers1            g_OrigResizeBuffers1     = nullptr;

D3D12_RESOURCE_BARRIER MakeBarrier(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER b{};
    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter  = after;
    return b;
}

DXGI_FORMAT ResolveConcreteRtvFormat(DXGI_FORMAT resFmt, DXGI_FORMAT viewFmt) noexcept {
    const DXGI_FORMAT f = (viewFmt != DXGI_FORMAT_UNKNOWN) ? viewFmt : resFmt;
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:                                return f;
    }
}

bool IsSimpleFancyColorFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return true;
    default:
        return false;
    }
}

bool IsSceneDepthFormat(DXGI_FORMAT resFmt, DXGI_FORMAT viewFmt) noexcept {
    auto check = [](DXGI_FORMAT f) noexcept -> bool {
        switch (f) {
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            return true;
        default:
            return false;
        }
    };
    return check(resFmt) || check(viewFmt);
}

DXGI_FORMAT PromoteTypedDepthToTypeless(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_D24_UNORM_S8_UINT:    return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT:            return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
    default:                               return fmt;
    }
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

const char* DxgiFormatTag(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:        return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:   return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_UNORM:        return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:   return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_R10G10B10A2_UNORM:     return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R11G11B10_FLOAT:       return "R11G11B10_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_FLOAT:    return "R16G16B16A16_FLOAT";
    case DXGI_FORMAT_D24_UNORM_S8_UINT:     return "D24_UNORM_S8_UINT";
    case DXGI_FORMAT_R24G8_TYPELESS:        return "R24G8_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT:             return "D32_FLOAT";
    case DXGI_FORMAT_R32_TYPELESS:          return "R32_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:  return "D32_FLOAT_S8X24_UINT";
    case DXGI_FORMAT_R32G8X24_TYPELESS:     return "R32G8X24_TYPELESS";
    default:                                return "OTHER";
    }
}

bool HookOne(void* target, void* detour, void** orig) {
    if (!target) return false;
    const MH_STATUS cr = MH_CreateHook(target, detour, orig);
    if (cr != MH_OK && cr != MH_ERROR_ALREADY_CREATED) return false;
    const MH_STATUS en = MH_EnableHook(target);
    return (en == MH_OK || en == MH_ERROR_ENABLED);
}

bool EnsureSpliceLists(ID3D12Device* dev) noexcept {
    if (!dev) return false;
    if (!g_SpliceFence) {
        if (FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_SpliceFence)))) return false;
    }
    if (!g_SpliceEvent) g_SpliceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (uint32_t i = 0u; i < kSpliceSlots; ++i) {
        if (!g_SpliceAlloc[i] && FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_SpliceAlloc[i])))) return false;
        if (!g_SpliceList[i]) {
            if (FAILED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, g_SpliceAlloc[i].Get(), nullptr, IID_PPV_ARGS(&g_SpliceList[i])))) return false;
            g_SpliceList[i]->Close();
        }
    }
    return true;
}

bool EnsureSfCompositeResources(ID3D12Device* dev) noexcept {
    if (!dev) return false;
    if (!g_SfCompRootSig) {
        D3D12_DESCRIPTOR_RANGE cSrv{};
        cSrv.RangeType          = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        cSrv.NumDescriptors     = 3u;
        cSrv.BaseShaderRegister = 0u;
        D3D12_ROOT_PARAMETER cp[2]{};
        cp[0].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
        cp[0].Descriptor.ShaderRegister = 0u;
        cp[0].ShaderVisibility          = D3D12_SHADER_VISIBILITY_PIXEL;
        cp[1].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cp[1].DescriptorTable           = { 1u, &cSrv };
        cp[1].ShaderVisibility          = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC crs{};
        crs.NumParameters = 2u;
        crs.pParameters   = cp;
        Microsoft::WRL::ComPtr<ID3DBlob> ser, err;
        if (FAILED(D3D12SerializeRootSignature(&crs, D3D_ROOT_SIGNATURE_VERSION_1, &ser, &err)) ||
            FAILED(dev->CreateRootSignature(0u, ser->GetBufferPointer(), ser->GetBufferSize(), IID_PPV_ARGS(&g_SfCompRootSig)))) {
            return false;
        }
    }
    if (!g_SfSrvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = kSpliceSlots * 3u;
        hd.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_SfSrvHeap)))) return false;
        g_SfSrvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    if (!g_SfRtvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC rd{};
        rd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rd.NumDescriptors = kSpliceSlots;
        if (FAILED(dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&g_SfRtvHeap)))) return false;
    }
    if (!g_SfCbUpload) {
        D3D12_HEAP_PROPERTIES upHp{};
        upHp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC cbd{};
        cbd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
        cbd.Width            = static_cast<UINT64>(kSpliceSlots) * 256ull;
        cbd.Height           = 1u;
        cbd.DepthOrArraySize = 1u;
        cbd.MipLevels        = 1u;
        cbd.SampleDesc.Count = 1u;
        cbd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(
                &upHp, D3D12_HEAP_FLAG_NONE, &cbd,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&g_SfCbUpload)))) {
            return false;
        }
        const D3D12_RANGE emptyR{ 0u, 0u };
        if (FAILED(g_SfCbUpload->Map(0u, &emptyR, reinterpret_cast<void**>(&g_SfMappedCb)))) {
            g_SfCbUpload.Reset();
            return false;
        }
    }
    return true;
}

ID3D12PipelineState* GetOrCreateSfCompositePso(ID3D12Device* dev, DXGI_FORMAT rtvFmt, uint32_t sampleCount, bool depthIsMsaa) noexcept {
    if (!dev || !g_SfCompRootSig || rtvFmt == DXGI_FORMAT_UNKNOWN) return nullptr;
    const uint32_t effSamples = std::max<uint32_t>(1u, sampleCount);
    const uint64_t key = (static_cast<uint64_t>(effSamples) << 33u) |
                         (depthIsMsaa ? (1ull << 32u) : 0ull) |
                         static_cast<uint64_t>(rtvFmt);
    if (auto it = g_SfCompPsos.find(key); it != g_SfCompPsos.end()) {
        return it->second.Get();
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC cpd{};
    cpd.pRootSignature                                   = g_SfCompRootSig.Get();
    cpd.VS                                               = { kLodCompositeVSDXIL, sizeof(kLodCompositeVSDXIL) };
    cpd.PS                                               = depthIsMsaa
        ? D3D12_SHADER_BYTECODE{ kLodCompositeMsaaPSDXIL, sizeof(kLodCompositeMsaaPSDXIL) }
        : D3D12_SHADER_BYTECODE{ kLodCompositePSDXIL,     sizeof(kLodCompositePSDXIL) };
    cpd.BlendState.RenderTarget[0].BlendEnable           = TRUE;
    cpd.BlendState.RenderTarget[0].SrcBlend              = D3D12_BLEND_SRC_ALPHA;
    cpd.BlendState.RenderTarget[0].DestBlend             = D3D12_BLEND_INV_SRC_ALPHA;
    cpd.BlendState.RenderTarget[0].BlendOp               = D3D12_BLEND_OP_ADD;
    cpd.BlendState.RenderTarget[0].SrcBlendAlpha         = D3D12_BLEND_ZERO;
    cpd.BlendState.RenderTarget[0].DestBlendAlpha        = D3D12_BLEND_ONE;
    cpd.BlendState.RenderTarget[0].BlendOpAlpha          = D3D12_BLEND_OP_ADD;
    cpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    cpd.SampleMask                                       = UINT_MAX;
    cpd.RasterizerState.FillMode                         = D3D12_FILL_MODE_SOLID;
    cpd.RasterizerState.CullMode                         = D3D12_CULL_MODE_NONE;
    cpd.RasterizerState.DepthClipEnable                  = FALSE;
    cpd.DepthStencilState.DepthEnable                    = FALSE;
    cpd.PrimitiveTopologyType                            = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    cpd.NumRenderTargets                                 = 1u;
    cpd.RTVFormats[0]                                    = rtvFmt;
    cpd.SampleDesc.Count                                 = effSamples;

    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    if (FAILED(dev->CreateGraphicsPipelineState(&cpd, IID_PPV_ARGS(&pso))) || !pso) {
        core::LogFormat("WARN", "[StandaloneSF] Failed to create composite PSO for fmt=%s (%u) msaa=%u depMsaa=%d",
                        DxgiFormatTag(rtvFmt), static_cast<unsigned>(rtvFmt), effSamples, depthIsMsaa ? 1 : 0);
        return nullptr;
    }
    ID3D12PipelineState* raw = pso.Get();
    g_SfCompPsos.emplace(key, std::move(pso));
    return raw;
}

bool RecordSimpleFancyComposite(
    ID3D12Device*              dev,
    ID3D12GraphicsCommandList* cmdList,
    uint32_t                   slot,
    ID3D12Resource*            colorTarget,
    DXGI_FORMAT                colorRtvFmt,
    D3D12_RESOURCE_STATES      colorState,
    ID3D12Resource*            nativeDepth,
    D3D12_RESOURCE_STATES      nativeDepthState,
    const BedrockLodOutputsV1& rout,
    uint32_t                   width,
    uint32_t                   height,
    uint32_t                   depthInverted
) noexcept {
    if (!dev || !cmdList || !colorTarget || !nativeDepth || !rout.lodColor || !rout.lodLinearDepth || width == 0u || height == 0u) {
        return false;
    }
    if (g_RtvStep == 0u) {
        g_RtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    if (!EnsureSfCompositeResources(dev)) return false;
    const D3D12_RESOURCE_DESC colorDesc = colorTarget->GetDesc();
    const D3D12_RESOURCE_DESC depthDesc = nativeDepth->GetDesc();
    const uint32_t colorSamples = std::max<uint32_t>(1u, colorDesc.SampleDesc.Count);
    const uint32_t depthSamples = std::max<uint32_t>(1u, depthDesc.SampleDesc.Count);
    const DXGI_FORMAT concreteFmt = ResolveConcreteRtvFormat(colorDesc.Format, colorRtvFmt);
    ID3D12PipelineState* pso = GetOrCreateSfCompositePso(dev, concreteFmt, colorSamples, depthSamples > 1u);
    if (!pso) return false;

    const uint32_t safeSlot = slot % kSpliceSlots;
    const float nearPlane = 0.05f;
    const float farPlane  = 512.0f;
    SfLodCompCBData ccb{};
    ccb.compParams[0] = rout.fadeStartBlocks;
    ccb.compParams[1] = rout.fadeEndBlocks;
    ccb.compParams[2] = rout.maxLodDistBlocks;
    ccb.compParams[3] = rout.fogDensity;
    ccb.fogColor[0]   = rout.fogColor[0];
    ccb.fogColor[1]   = rout.fogColor[1];
    ccb.fogColor[2]   = rout.fogColor[2];
    ccb.fogColor[3]   = nearPlane;
    ccb.sizes[0]      = width;
    ccb.sizes[1]      = height;
    ccb.sizes[2]      = depthInverted;
    std::memcpy(&ccb.sizes[3], &farPlane, sizeof(uint32_t));

    const uint64_t cbOff = static_cast<uint64_t>(safeSlot) * 256ull;
    std::memcpy(g_SfMappedCb + cbOff, &ccb, sizeof(ccb));

    D3D12_CPU_DESCRIPTOR_HANDLE srvC = g_SfSrvHeap->GetCPUDescriptorHandleForHeapStart();
    srvC.ptr += static_cast<SIZE_T>(safeSlot * 3u) * g_SfSrvStep;
    D3D12_GPU_DESCRIPTOR_HANDLE srvG = g_SfSrvHeap->GetGPUDescriptorHandleForHeapStart();
    srvG.ptr += static_cast<UINT64>(safeSlot * 3u) * g_SfSrvStep;

    auto mkTexSrv = [&](ID3D12Resource* r, DXGI_FORMAT fmt, uint32_t idx, bool isMsaa) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = srvC;
        h.ptr += static_cast<SIZE_T>(idx) * g_SfSrvStep;
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format                  = fmt;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (isMsaa) {
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        } else {
            d.ViewDimension       = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipLevels = 1u;
        }
        dev->CreateShaderResourceView(r, &d, h);
    };
    mkTexSrv(rout.lodColor, rout.lodColor->GetDesc().Format, 0u, false);
    mkTexSrv(rout.lodLinearDepth, DXGI_FORMAT_R32_FLOAT, 1u, false);
    mkTexSrv(nativeDepth, ResolveDepthSrvFormat(depthDesc.Format), 2u, depthSamples > 1u);

    D3D12_CPU_DESCRIPTOR_HANDLE rtvH = g_SfRtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtvH.ptr += static_cast<SIZE_T>(safeSlot) * g_RtvStep;
    D3D12_RENDER_TARGET_VIEW_DESC rtvD{};
    rtvD.Format        = concreteFmt;
    rtvD.ViewDimension = (colorSamples > 1u) ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(colorTarget, &rtvD, rtvH);

    D3D12_RESOURCE_BARRIER pre[4]{};
    uint32_t pn = 0u;
    pre[pn++] = MakeBarrier(rout.lodColor,       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    pre[pn++] = MakeBarrier(rout.lodLinearDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (colorState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        pre[pn++] = MakeBarrier(colorTarget, colorState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if ((nativeDepthState & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0u) {
        pre[pn++] = MakeBarrier(nativeDepth, nativeDepthState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    cmdList->ResourceBarrier(pn, pre);

    D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f };
    D3D12_RECT     sc{ 0, 0, static_cast<LONG>(width), static_cast<LONG>(height) };
    cmdList->RSSetViewports(1u, &vp);
    cmdList->RSSetScissorRects(1u, &sc);
    cmdList->OMSetRenderTargets(1u, &rtvH, FALSE, nullptr);

    ID3D12DescriptorHeap* heaps[] = { g_SfSrvHeap.Get() };
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetGraphicsRootSignature(g_SfCompRootSig.Get());
    cmdList->SetGraphicsRootConstantBufferView(0u, g_SfCbUpload->GetGPUVirtualAddress() + cbOff);
    cmdList->SetGraphicsRootDescriptorTable(1u, srvG);
    cmdList->SetPipelineState(pso);
    cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmdList->DrawInstanced(3u, 1u, 0u, 0u);

    for (uint32_t i = 0u; i < pn; ++i) std::swap(pre[i].Transition.StateBefore, pre[i].Transition.StateAfter);
    cmdList->ResourceBarrier(pn, pre);
    return true;
}

void PollGamepadMenuChord(HWND hwnd) noexcept {
    if (!hwnd) return;
    const uint64_t nowMs = ::GetTickCount64();
    if (nowMs - g_LastChordPollMs < 50ull) return;
    g_LastChordPollMs = nowMs;

    if (!g_XInputProbed) {
        g_XInputProbed = true;
        static constexpr const wchar_t* kXInputDlls[] = { L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll" };
        for (const wchar_t* dllName : kXInputDlls) {
            HMODULE hm = ::GetModuleHandleW(dllName);
            if (!hm) hm = ::LoadLibraryW(dllName);
            if (hm) {
                g_XInputGetState = reinterpret_cast<FnXInputGetState>(::GetProcAddress(hm, "XInputGetState"));
                if (g_XInputGetState) break;
            }
        }
    }
    if (!g_XInputGetState) return;

    // LB (0x0100) + RB (0x0200) + (Start (0x0010) | Back (0x0020))
    constexpr WORD kShoulders = 0x0100u | 0x0200u;
    constexpr WORD kMenuBtns  = 0x0010u | 0x0020u;
    bool chordDown = false;
    for (DWORD pad = 0u; pad < 4u; ++pad) {
        DynamicXInputState st{};
        if (g_XInputGetState(pad, &st) == ERROR_SUCCESS) {
            const WORD b = st.Gamepad.wButtons;
            if ((b & kShoulders) == kShoulders && (b & kMenuBtns) != 0u) {
                chordDown = true;
                break;
            }
        }
    }
    if (chordDown && !g_ChordWasDown && (nowMs - g_LastChordToggleMs >= 450ull)) {
        g_LastChordToggleMs = nowMs;
        ::PostMessageW(hwnd, WM_KEYDOWN, VK_F9, 0);
    }
    g_ChordWasDown = chordDown;
}

void QueryDeviceAdapterForEnv(ID3D12Device* dev) noexcept {
    if (!dev) return;
    const LUID luid = dev->GetAdapterLuid();
    Microsoft::WRL::ComPtr<IDXGIFactory4> fac;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) && fac) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adp;
        if (SUCCEEDED(fac->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adp))) && adp) {
            DXGI_ADAPTER_DESC1 ad{};
            if (SUCCEEDED(adp->GetDesc1(&ad))) {
                core::SettingsManager::Instance().DetectRuntimeEnvironment(ad.Description);
            }
        }
    }
}

bool ShouldPromoteDepthForSrv(const D3D12_RESOURCE_DESC* pDesc, D3D12_RESOURCE_DESC& outMod) noexcept {
    if (!pDesc) return false;
    if (pDesc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return false;
    if (pDesc->Width < 640u || pDesc->Height < 360u || pDesc->SampleDesc.Count < 1u) return false;
    if ((pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0u) return false;
    if (!IsSceneDepthFormat(pDesc->Format, DXGI_FORMAT_UNKNOWN)) return false;

    const DXGI_FORMAT typeless = PromoteTypedDepthToTypeless(pDesc->Format);
    const bool denySrv = ((pDesc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0u);
    if (!denySrv && typeless == pDesc->Format) return false;

    outMod = *pDesc;
    outMod.Flags &= ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    outMod.Format = typeless;
    return true;
}

HRESULT STDMETHODCALLTYPE HookCreateCommittedRes(
    ID3D12Device* self, const D3D12_HEAP_PROPERTIES* pHeapProps, D3D12_HEAP_FLAGS heapFlags,
    const D3D12_RESOURCE_DESC* pDesc, D3D12_RESOURCE_STATES initialState,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riid, void** ppvResource
) {
    if (g_InternalDepth > 0) {
        return g_OrigCreateCommittedRes(self, pHeapProps, heapFlags, pDesc, initialState, pOptimizedClearValue, riid, ppvResource);
    }

    D3D12_RESOURCE_DESC mod{};
    bool promoted = false;
    HRESULT hr = E_FAIL;
    if (ShouldPromoteDepthForSrv(pDesc, mod)) {
        hr = g_OrigCreateCommittedRes(self, pHeapProps, heapFlags, &mod, initialState, pOptimizedClearValue, riid, ppvResource);
        if (SUCCEEDED(hr)) {
            promoted = true;
        } else {
            hr = g_OrigCreateCommittedRes(self, pHeapProps, heapFlags, pDesc, initialState, pOptimizedClearValue, riid, ppvResource);
        }
    } else {
        hr = g_OrigCreateCommittedRes(self, pHeapProps, heapFlags, pDesc, initialState, pOptimizedClearValue, riid, ppvResource);
    }

    if (SUCCEEDED(hr) && ppvResource && *ppvResource && pDesc &&
        pDesc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && pDesc->Width >= 640u && pDesc->Height >= 360u) {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        if (SUCCEEDED(static_cast<IUnknown*>(*ppvResource)->QueryInterface(IID_PPV_ARGS(&res))) && res) {
            std::lock_guard<std::mutex> lk(g_Mutex);
            g_ResStates[res.Get()] = initialState;
            if (promoted && pDesc->Format != mod.Format) {
                g_PromotedDepthOrigFmt[res.Get()] = pDesc->Format;
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreatePlacedRes(
    ID3D12Device* self, ID3D12Heap* pHeap, UINT64 heapOffset,
    const D3D12_RESOURCE_DESC* pDesc, D3D12_RESOURCE_STATES initialState,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riid, void** ppvResource
) {
    if (g_InternalDepth > 0) {
        return g_OrigCreatePlacedRes(self, pHeap, heapOffset, pDesc, initialState, pOptimizedClearValue, riid, ppvResource);
    }

    D3D12_RESOURCE_DESC mod{};
    bool promoted = false;
    HRESULT hr = E_FAIL;
    if (ShouldPromoteDepthForSrv(pDesc, mod)) {
        hr = g_OrigCreatePlacedRes(self, pHeap, heapOffset, &mod, initialState, pOptimizedClearValue, riid, ppvResource);
        if (SUCCEEDED(hr)) {
            promoted = true;
        } else {
            hr = g_OrigCreatePlacedRes(self, pHeap, heapOffset, pDesc, initialState, pOptimizedClearValue, riid, ppvResource);
        }
    } else {
        hr = g_OrigCreatePlacedRes(self, pHeap, heapOffset, pDesc, initialState, pOptimizedClearValue, riid, ppvResource);
    }

    if (SUCCEEDED(hr) && ppvResource && *ppvResource && pDesc &&
        pDesc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && pDesc->Width >= 640u && pDesc->Height >= 360u) {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        if (SUCCEEDED(static_cast<IUnknown*>(*ppvResource)->QueryInterface(IID_PPV_ARGS(&res))) && res) {
            std::lock_guard<std::mutex> lk(g_Mutex);
            g_ResStates[res.Get()] = initialState;
            if (promoted && pDesc->Format != mod.Format) {
                g_PromotedDepthOrigFmt[res.Get()] = pDesc->Format;
            }
        }
    }
    return hr;
}

void STDMETHODCALLTYPE HookCreateRtv(ID3D12Device* self, ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    g_OrigCreateRtv(self, res, d, h);
    if (g_InternalDepth > 0 || !res) return;
    const DXGI_FORMAT viewFmt = (d != nullptr && d->Format != DXGI_FORMAT_UNKNOWN)
        ? d->Format
        : ResolveConcreteRtvFormat(res->GetDesc().Format, DXGI_FORMAT_UNKNOWN);
    std::lock_guard<std::mutex> lk(g_Mutex);
    g_RtvMap[h.ptr] = RtvEntry{ res, viewFmt };
}

void STDMETHODCALLTYPE HookCreateDsv(ID3D12Device* self, ID3D12Resource* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    D3D12_DEPTH_STENCIL_VIEW_DESC fallbackDesc{};
    const D3D12_DEPTH_STENCIL_VIEW_DESC* useDesc = d;
    DXGI_FORMAT viewFmt = (d != nullptr) ? d->Format : DXGI_FORMAT_UNKNOWN;
    if (g_InternalDepth == 0 && res && d == nullptr) {
        std::lock_guard<std::mutex> lk(g_Mutex);
        if (auto it = g_PromotedDepthOrigFmt.find(res); it != g_PromotedDepthOrigFmt.end()) {
            fallbackDesc.Format        = it->second;
            fallbackDesc.ViewDimension = (res->GetDesc().SampleDesc.Count > 1u)
                ? D3D12_DSV_DIMENSION_TEXTURE2DMS
                : D3D12_DSV_DIMENSION_TEXTURE2D;
            useDesc                    = &fallbackDesc;
            viewFmt                    = it->second;
        }
    }
    g_OrigCreateDsv(self, res, useDesc, h);
    if (g_InternalDepth > 0 || !res) return;
    if (viewFmt == DXGI_FORMAT_UNKNOWN) viewFmt = res->GetDesc().Format;
    std::lock_guard<std::mutex> lk(g_Mutex);
    g_DsvMap[h.ptr] = DsvEntry{ res, viewFmt };
}

void STDMETHODCALLTYPE HookCopyDescSimple(
    ID3D12Device* self, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dst,
    D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type
) {
    g_OrigCopyDescSimple(self, count, dst, src, type);
    if (g_InternalDepth > 0 || count == 0u) return;
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) return;
    const UINT step = self->GetDescriptorHandleIncrementSize(type);
    std::lock_guard<std::mutex> lk(g_Mutex);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {
        for (UINT i = 0u; i < count; ++i) {
            auto it = g_RtvMap.find(src.ptr + static_cast<SIZE_T>(i) * step);
            if (it != g_RtvMap.end()) g_RtvMap[dst.ptr + static_cast<SIZE_T>(i) * step] = it->second;
        }
    } else {
        for (UINT i = 0u; i < count; ++i) {
            auto it = g_DsvMap.find(src.ptr + static_cast<SIZE_T>(i) * step);
            if (it != g_DsvMap.end()) g_DsvMap[dst.ptr + static_cast<SIZE_T>(i) * step] = it->second;
        }
    }
}

void STDMETHODCALLTYPE HookClearDsv(
    ID3D12GraphicsCommandList* self, D3D12_CPU_DESCRIPTOR_HANDLE dsv,
    D3D12_CLEAR_FLAGS clearFlags, FLOAT depth, UINT8 stencil, UINT numRects, const D3D12_RECT* pRects
) {
    g_OrigClearDsv(self, dsv, clearFlags, depth, stencil, numRects, pRects);
    if (g_InternalDepth > 0 || (clearFlags & D3D12_CLEAR_FLAG_DEPTH) == 0u) return;
    std::lock_guard<std::mutex> lk(g_Mutex);
    auto it = g_DsvMap.find(dsv.ptr);
    if (it == g_DsvMap.end() || !it->second.res) return;
    ID3D12Resource* dsvRes = it->second.res;
    g_DepthClearVal[dsvRes] = depth;

    // In Simple/Fancy, a 2nd ClearDepthStencilView on the active scene depth buffer after scene draws
    // marks the start of the first-person held-item pass: stop advancing g_SimpleLastSceneList!
    if (!g_GbufSeenThisFrame && g_SimpleSeenThisFrame && dsvRes == g_SimpleDepth) {
        g_SimpleHandClearSeen = true;
        g_SimpleStopLists.insert(self);
        if (self == g_SimpleLastSceneList) {
            g_SimpleMidListHandClear = true;
        }
    }
}

void STDMETHODCALLTYPE HookResourceBarrier(ID3D12GraphicsCommandList* self, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
    g_OrigResBarrier(self, count, barriers);
    if (g_InternalDepth > 0 || count == 0u || !barriers) return;
    std::lock_guard<std::mutex> lk(g_Mutex);
    for (UINT i = 0u; i < count; ++i) {
        if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && barriers[i].Transition.pResource) {
            ID3D12Resource* r = barriers[i].Transition.pResource;
            if (r == g_DeferredHdr && g_HdrStateBeforeList.find(self) == g_HdrStateBeforeList.end()) {
                g_HdrStateBeforeList[self] = barriers[i].Transition.StateBefore;
            }
            if (r == g_OpaqueDepth && g_DepthStateBeforeList.find(self) == g_DepthStateBeforeList.end()) {
                g_DepthStateBeforeList[self] = barriers[i].Transition.StateBefore;
            }
            if (r == g_SimpleColor) {
                auto& st = g_SimpleResStateAfterList[self];
                st.colorState = barriers[i].Transition.StateAfter;
                st.hasColor   = true;
                constexpr D3D12_RESOURCE_STATES kStopMask =
                    D3D12_RESOURCE_STATE_RESOLVE_SOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE |
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if ((barriers[i].Transition.StateBefore & D3D12_RESOURCE_STATE_RENDER_TARGET) != 0 &&
                    (barriers[i].Transition.StateAfter & kStopMask) != 0) {
                    g_SimpleStopLists.insert(self);
                }
            }
            if (r == g_SimpleDepth) {
                auto& st = g_SimpleResStateAfterList[self];
                st.depthState = barriers[i].Transition.StateAfter;
                st.hasDepth   = true;
            }
            g_ResStates[r] = barriers[i].Transition.StateAfter;
        }
    }
}

void STDMETHODCALLTYPE HookOMSetRT(
    ID3D12GraphicsCommandList* self, UINT numRtvs, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
    BOOL singleRange, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv
) {
    g_OrigOMSetRT(self, numRtvs, rtvs, singleRange, dsv);
    if (g_InternalDepth > 0 || numRtvs == 0u || !rtvs) return;
    std::lock_guard<std::mutex> lk(g_Mutex);

    auto lookupRtvEntry = [&](UINT idx) noexcept -> RtvEntry {
        const SIZE_T ptr = singleRange ? (rtvs[0].ptr + static_cast<SIZE_T>(idx) * g_RtvStep) : rtvs[idx].ptr;
        auto it = g_RtvMap.find(ptr);
        return (it != g_RtvMap.end()) ? it->second : RtvEntry{};
    };

    // Track HUD/UI onset in Simple/Fancy: same SceneColor bound WITHOUT a depth buffer after scene passes
    if (!dsv) {
        if (numRtvs == 1u && !g_GbufSeenThisFrame && g_SimpleSeenThisFrame && g_SimpleColor != nullptr) {
            const RtvEntry e0 = lookupRtvEntry(0u);
            if (e0.res == g_SimpleColor && g_SimpleFirstHudList == nullptr && self != g_SimpleLastSceneList) {
                g_SimpleFirstHudList = self;
            }
        }
        return;
    }

    auto dit = g_DsvMap.find(dsv->ptr);
    if (dit == g_DsvMap.end() || !dit->second.res) return;
    ID3D12Resource* dsvRes = dit->second.res;
    const DXGI_FORMAT dsvViewFmt = dit->second.viewFmt;
    const auto dd = dsvRes->GetDesc();

    // 1. Lock g_OpaqueDepth strictly from Vibrant Visuals' 3-MRT G-Buffer pass:
    //    RT0=R16G16B16A16_UINT, RT1=R8G8B8A8_UNORM, RT2=R16G16B16A16_FLOAT + matching-size DSV (>= 640x360).
    if (numRtvs == 3u) {
        ID3D12Resource* r0 = lookupRtvEntry(0u).res;
        ID3D12Resource* r1 = lookupRtvEntry(1u).res;
        ID3D12Resource* r2 = lookupRtvEntry(2u).res;
        if (r0 && r1 && r2) {
            const auto d0 = r0->GetDesc();
            const auto d1 = r1->GetDesc();
            const auto d2 = r2->GetDesc();
            if (d0.Format == DXGI_FORMAT_R16G16B16A16_UINT &&
                d1.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
                d2.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
                d0.Width >= 640u && d0.Height >= 360u &&
                dd.Width == d0.Width && dd.Height == d0.Height) {
                const uint32_t w32 = static_cast<uint32_t>(d0.Width);
                if (!g_GbufSeenThisFrame || g_OpaqueDepth == nullptr || g_TargetW != w32 || g_TargetH != d0.Height) {
                    g_OpaqueDepth         = dsvRes;
                    g_GbufSeenThisFrame   = true;
                    g_SimpleSeenThisFrame = false;
                    g_TargetW             = w32;
                    g_TargetH             = d0.Height;
                } else if (dsvRes != g_OpaqueDepth) {
                    // 2nd 3-MRT pass is Translucent Prepass: preserve g_OpaqueDepth and capture translucentDepth separately!
                    g_TranslucentDepth = dsvRes;
                }
            }
        }
        return;
    }

    // 2. Vibrant Visuals path: lock g_DeferredHdr & g_FirstForwardHdrList ONLY when numRtvs == 1
    //    (rejecting numRtvs==2 ItemInHandForwardPBR), RT0 == R11G11B10_FLOAT, matching MRT dims, and dsv == g_OpaqueDepth.
    if (numRtvs == 1u && g_GbufSeenThisFrame && g_OpaqueDepth != nullptr && dsvRes == g_OpaqueDepth) {
        const RtvEntry e0 = lookupRtvEntry(0u);
        if (e0.res) {
            const auto rd = e0.res->GetDesc();
            if (rd.Format == DXGI_FORMAT_R11G11B10_FLOAT &&
                static_cast<uint32_t>(rd.Width) == g_TargetW && rd.Height == g_TargetH) {
                g_DeferredHdr      = e0.res;
                g_HdrSeenThisFrame = true;
                if (g_FirstForwardHdrList == nullptr) {
                    g_FirstForwardHdrList = self;
                }
                if (g_LastLoggedHdr != g_DeferredHdr || g_LastLoggedDepth != g_OpaqueDepth ||
                    g_LastLoggedW != g_TargetW || g_LastLoggedH != g_TargetH) {
                    g_LastLoggedHdr   = g_DeferredHdr;
                    g_LastLoggedDepth = g_OpaqueDepth;
                    g_LastLoggedW     = g_TargetW;
                    g_LastLoggedH     = g_TargetH;
                    core::SettingsManager::Instance().SetStandaloneModeInfo(
                        core::StandalonePipelineMode::VibrantVisuals,
                        static_cast<uint32_t>(rd.Format),
                        static_cast<uint32_t>(dd.Format),
                        g_TargetW, g_TargetH
                    );
                    core::LogFormat("INFO", "[StandaloneVV] locked deferredHdr=%p opaqueDepth=%p mrt=%ux%u (swap=%ux%u)",
                                    static_cast<void*>(g_DeferredHdr), static_cast<void*>(g_OpaqueDepth),
                                    g_TargetW, g_TargetH, g_SwapW, g_SwapH);
                }
            }
        }
        return;
    }

    // 3. Simple & Fancy forward path (no 3-MRT G-Buffer present):
    //    Latch primary single forward SceneColor RTV (RGBA8/BGRA8/RGB10A2/RGBA16F/R11G11B10F, non-MSAA)
    //    paired with SceneDepth DSV (D24S8 / D32F / D32S8, rejecting D16 shadow maps and tiny UI/atlas RTs).
    if (numRtvs == 1u && !g_GbufSeenThisFrame) {
        const RtvEntry e0 = lookupRtvEntry(0u);
        if (!e0.res) return;
        const auto rd = e0.res->GetDesc();
        const DXGI_FORMAT rtvFmt = ResolveConcreteRtvFormat(rd.Format, e0.viewFmt);
        if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
        if (rd.SampleDesc.Count < 1u || rd.SampleDesc.Count != dd.SampleDesc.Count) return;
        if (rd.Width < 640u || rd.Height < 360u || dd.Width != rd.Width || dd.Height != rd.Height) return;
        if (!IsSimpleFancyColorFormat(rtvFmt)) return;
        if (!IsSceneDepthFormat(dd.Format, dsvViewFmt)) return;

        const uint32_t w32 = static_cast<uint32_t>(rd.Width);
        const uint32_t h32 = rd.Height;
        bool exactSwap = false;
        if (g_SwapW > 0u && g_SwapH > 0u) {
            exactSwap = (w32 == g_SwapW && h32 == g_SwapH);
            if (!exactSwap) {
                // Allow dynamic resolution (>= 50% swapchain dims with matching aspect ratio); reject tiny icon/preview RTs
                if (w32 * 2u < g_SwapW || h32 * 2u < g_SwapH) return;
                const float rAsp = static_cast<float>(w32) / static_cast<float>(h32);
                const float sAsp = static_cast<float>(g_SwapW) / static_cast<float>(g_SwapH);
                if (std::fabs(rAsp - sAsp) > 0.10f) return;
            }
        }

        const bool shouldLatch = !g_SimpleSeenThisFrame ||
                                 (!g_SimpleExactSwap && exactSwap) ||
                                 (g_SimpleColor == nullptr || g_SimpleDepth == nullptr);
        if (shouldLatch) {
            if (g_SimpleColor != e0.res || g_SimpleDepth != dsvRes) {
                g_SimpleSceneLists.clear();
                g_SimpleStopLists.clear();
            }
            g_SimpleColor            = e0.res;
            g_SimpleDepth            = dsvRes;
            g_SimpleColorFmt         = rtvFmt;
            g_SimpleDepthFmt         = (dsvViewFmt != DXGI_FORMAT_UNKNOWN) ? dsvViewFmt : dd.Format;
            g_SimpleW                = w32;
            g_SimpleH                = h32;
            g_SimpleExactSwap        = exactSwap;
            g_SimpleSeenThisFrame    = true;
            g_SimpleHandClearSeen    = false;
            g_SimpleMidListHandClear = false;
            g_SimpleSceneBindCount   = 1u;
            g_SimplePrevSceneList    = nullptr;
            g_SimpleLastSceneList    = self;
            g_SimpleFirstHudList     = nullptr;
            g_SimpleSceneLists.insert(self);
        } else if (e0.res == g_SimpleColor && dsvRes == g_SimpleDepth) {
            ++g_SimpleSceneBindCount;
            g_SimpleSceneLists.insert(self);
            if (!g_SimpleHandClearSeen && g_SimpleFirstHudList == nullptr) {
                if (self != g_SimpleLastSceneList) {
                    g_SimplePrevSceneList = g_SimpleLastSceneList;
                    g_SimpleLastSceneList = self;
                }
            }
        }

        if (e0.res == g_SimpleColor && dsvRes == g_SimpleDepth) {
            auto& st = g_SimpleResStateAfterList[self];
            st.colorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
            st.hasColor   = true;
            if (!st.hasDepth) {
                const auto curDepIt = g_ResStates.find(dsvRes);
                st.depthState = (curDepIt != g_ResStates.end() &&
                                 (curDepIt->second & D3D12_RESOURCE_STATE_DEPTH_READ) != 0u &&
                                 (curDepIt->second & D3D12_RESOURCE_STATE_DEPTH_WRITE) == 0u)
                    ? curDepIt->second
                    : D3D12_RESOURCE_STATE_DEPTH_WRITE;
                st.hasDepth = true;
            }
        }

        if (g_LastLoggedSfColor != g_SimpleColor || g_LastLoggedSfDepth != g_SimpleDepth ||
            g_LastLoggedSfW != g_SimpleW || g_LastLoggedSfH != g_SimpleH) {
            g_LastLoggedSfColor = g_SimpleColor;
            g_LastLoggedSfDepth = g_SimpleDepth;
            g_LastLoggedSfW     = g_SimpleW;
            g_LastLoggedSfH     = g_SimpleH;
            core::SettingsManager::Instance().SetStandaloneModeInfo(
                core::StandalonePipelineMode::SimpleFancy,
                static_cast<uint32_t>(g_SimpleColorFmt),
                static_cast<uint32_t>(g_SimpleDepthFmt),
                g_SimpleW, g_SimpleH
            );
            core::LogFormat("INFO", "[StandaloneSF] locked SceneColor=%p (%s) SceneDepth=%p (%s) %ux%u (swap=%ux%u exact=%d)",
                            static_cast<void*>(g_SimpleColor), DxgiFormatTag(g_SimpleColorFmt),
                            static_cast<void*>(g_SimpleDepth), DxgiFormatTag(g_SimpleDepthFmt),
                            g_SimpleW, g_SimpleH, g_SwapW, g_SwapH, g_SimpleExactSwap ? 1 : 0);
        }
    }
}

void BindLiveDevice(ID3D12Device* dev) noexcept;

void STDMETHODCALLTYPE HookExecLists(ID3D12CommandQueue* self, UINT numLists, ID3D12CommandList* const* lists) {
    if (g_InternalDepth > 0 || self->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        g_OrigExecLists(self, numLists, lists);
        return;
    }
    if (g_Queue == nullptr) g_Queue = self;
    if (g_Device == nullptr) {
        Microsoft::WRL::ComPtr<ID3D12Device> liveDev;
        if (SUCCEEDED(self->GetDevice(IID_PPV_ARGS(&liveDev))) && liveDev) {
            BindLiveDevice(liveDev.Get());
        }
    }

    ID3D12Device* dev = nullptr;
    ID3D12Resource* colorRes = nullptr;
    ID3D12Resource* dep = nullptr;
    ID3D12Resource* transDep = nullptr;
    DXGI_FORMAT colorRtvFmt = DXGI_FORMAT_R11G11B10_FLOAT;
    D3D12_RESOURCE_STATES colorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_STATES depState   = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    uint32_t w = 0u, h = 0u;
    uint32_t insertPos = UINT32_MAX;
    uint32_t sfDepthInverted = 0u;
    bool isSimpleFancy = false;
    bool shouldSplice = false;
    {
        std::lock_guard<std::mutex> lk(g_Mutex);
        if (!g_Queue) g_Queue = self;

        // Path 1: Vibrant Visuals deferredHdr (R11G11B10_FLOAT) — splice BEFORE g_FirstForwardHdrList
        if (!g_SplicedThisFrame && numLists >= 16u && g_Device &&
            g_GbufSeenThisFrame && g_HdrSeenThisFrame &&
            g_DeferredHdr && g_OpaqueDepth && g_TargetW > 0u &&
            g_FirstForwardHdrList != nullptr) {
            for (uint32_t i = 0u; i < numLists; ++i) {
                if (lists[i] == g_FirstForwardHdrList) {
                    insertPos = i;
                    break;
                }
            }
            if (insertPos != UINT32_MAX) {
                dev         = g_Device;
                colorRes    = g_DeferredHdr;
                dep         = g_OpaqueDepth;
                transDep    = g_TranslucentDepth;
                colorRtvFmt = DXGI_FORMAT_R11G11B10_FLOAT;
                w           = g_TargetW;
                h           = g_TargetH;
                if (auto it = g_HdrStateBeforeList.find(g_FirstForwardHdrList); it != g_HdrStateBeforeList.end()) {
                    colorState = it->second;
                } else if (auto st = g_ResStates.find(colorRes); st != g_ResStates.end()) {
                    colorState = st->second;
                }
                if (auto it = g_DepthStateBeforeList.find(g_FirstForwardHdrList); it != g_DepthStateBeforeList.end()) {
                    depState = it->second;
                } else if (auto st = g_ResStates.find(dep); st != g_ResStates.end()) {
                    depState = st->second;
                }
                g_SplicedThisFrame = true;
                shouldSplice       = true;
                isSimpleFancy      = false;
            }
        }
        // Path 2: Simple & Fancy forward SceneColor + SceneDepth — splice AFTER ALL scene-depth lists in true GPU order (before hand/resolve/HUD)
        else if (!g_SplicedThisFrame && numLists >= 1u && g_Device &&
                 !g_GbufSeenThisFrame && g_SimpleSeenThisFrame &&
                 g_SimpleColor && g_SimpleDepth && g_SimpleW > 0u) {
            const bool allowSingleList = (numLists >= 2u) || g_SimpleHandClearSeen ||
                                         (g_SimpleFirstHudList != nullptr) || (g_SimpleSceneBindCount >= 2u);
            ID3D12GraphicsCommandList* anchorList = nullptr;
            if (allowSingleList) {
                uint32_t firstStop = numLists;
                for (uint32_t i = 0u; i < numLists; ++i) {
                    auto* gcl = static_cast<ID3D12GraphicsCommandList*>(lists[i]);
                    if (g_SimpleStopLists.find(gcl) != g_SimpleStopLists.end()) {
                        firstStop = i;
                        break;
                    }
                }
                for (uint32_t i = 0u; i < firstStop; ++i) {
                    auto* gcl = static_cast<ID3D12GraphicsCommandList*>(lists[i]);
                    if (g_SimpleSceneLists.find(gcl) != g_SimpleSceneLists.end()) {
                        insertPos  = i + 1u;
                        anchorList = gcl;
                    }
                }
                if (insertPos == UINT32_MAX && firstStop > 0u && firstStop < numLists) {
                    insertPos  = firstStop;
                    anchorList = static_cast<ID3D12GraphicsCommandList*>(lists[firstStop - 1u]);
                }
            }
            if (insertPos != UINT32_MAX) {
                const auto dd = g_SimpleDepth->GetDesc();
                if ((dd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0u) {
                    if (!g_WarnedDenySrvDepth) {
                        g_WarnedDenySrvDepth = true;
                        core::LogWarn("[StandaloneSF] SceneDepth has DENY_SHADER_RESOURCE; skipping splice safely.");
                    }
                } else {
                    dev         = g_Device;
                    colorRes    = g_SimpleColor;
                    dep         = g_SimpleDepth;
                    transDep    = g_SimpleDepth;
                    colorRtvFmt = g_SimpleColorFmt;
                    w           = g_SimpleW;
                    h           = g_SimpleH;
                    if (auto it = g_SimpleResStateAfterList.find(anchorList); it != g_SimpleResStateAfterList.end()) {
                        if (it->second.hasColor) colorState = it->second.colorState;
                        if (it->second.hasDepth) depState   = it->second.depthState;
                    } else {
                        if (auto st = g_ResStates.find(colorRes); st != g_ResStates.end()) colorState = st->second;
                        if (auto st = g_ResStates.find(dep);      st != g_ResStates.end()) depState   = st->second;
                    }
                    if (auto cit = g_DepthClearVal.find(dep); cit != g_DepthClearVal.end()) {
                        sfDepthInverted = (cit->second < 0.5f) ? 1u : 0u;
                    }
                    g_SplicedThisFrame = true;
                    shouldSplice       = true;
                    isSimpleFancy      = true;
                }
            }
        }
    }

    if (!shouldSplice) {
        g_OrigExecLists(self, numLists, lists);
        return;
    }

    ScopedInternal guard;
    if (!EnsureSpliceLists(dev)) {
        g_OrigExecLists(self, numLists, lists);
        return;
    }

    const uint32_t slot = g_FrameIndex % kSpliceSlots;
    if (g_SpliceFenceVal[slot] > 0ull && g_SpliceFence->GetCompletedValue() < g_SpliceFenceVal[slot]) {
        bool fenceOk = false;
        if (SUCCEEDED(g_SpliceFence->SetEventOnCompletion(g_SpliceFenceVal[slot], g_SpliceEvent))) {
            fenceOk = (WaitForSingleObject(g_SpliceEvent, 2000u) == WAIT_OBJECT_0);
        }
        if (!fenceOk) {
            core::LogWarn("[StandaloneD3D12Hook] Splice fence wait timed out; skipping frame to protect in-flight allocator.");
            g_OrigExecLists(self, numLists, lists);
            return;
        }
    }

    bool splicedOk = false;
    if (SUCCEEDED(g_SpliceAlloc[slot]->Reset()) && SUCCEEDED(g_SpliceList[slot]->Reset(g_SpliceAlloc[slot].Get(), nullptr))) {
        BedrockLodRenderContextV1 rctx{};
        rctx.structSize             = sizeof(BedrockLodRenderContextV1);
        rctx.abiVersion             = BEDROCK_MOD_INTEROP_ABI_V1;
        rctx.outputWidth            = w;
        rctx.outputHeight           = h;
        rctx.frameIndex             = g_FrameIndex;
        rctx.d3d12YDown             = 1u;
        rctx.nativeOpaqueDepth      = dep;
        rctx.nativeTranslucentDepth = (transDep != nullptr) ? transDep : dep;

        const D3D12_RESOURCE_STATES kDepSrvState =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (depState != kDepSrvState) {
            D3D12_RESOURCE_BARRIER dToSrv = MakeBarrier(dep, depState, kDepSrvState);
            g_SpliceList[slot]->ResourceBarrier(1u, &dToSrv);
        }

        BedrockLodOutputsV1 rout{};
        bool recordedGpuWork = false;
        const bool hasValid = render::HorizonRenderer::Instance().RecordLodPasses(
            dev, g_SpliceList[slot].Get(), rctx, rout, false, &recordedGpuWork
        );
        if (hasValid) {
            if (!isSimpleFancy || colorRtvFmt == DXGI_FORMAT_R11G11B10_FLOAT) {
                render::HorizonRenderer::Instance().RecordStandaloneComposite(
                    g_SpliceList[slot].Get(), colorRes, colorState, dep, kDepSrvState, w, h
                );
            } else {
                RecordSimpleFancyComposite(
                    dev, g_SpliceList[slot].Get(), slot,
                    colorRes, colorRtvFmt, colorState,
                    dep, kDepSrvState, rout, w, h, sfDepthInverted
                );
            }
        }

        if (depState != kDepSrvState) {
            D3D12_RESOURCE_BARRIER dRestore = MakeBarrier(dep, kDepSrvState, depState);
            g_SpliceList[slot]->ResourceBarrier(1u, &dRestore);
        }
        if (hasValid || recordedGpuWork) {
            splicedOk = SUCCEEDED(g_SpliceList[slot]->Close());
        } else {
            g_SpliceList[slot]->Close();
        }
    }

    if (splicedOk) {
        if (!isSimpleFancy && !g_LoggedFirstSplice) {
            g_LoggedFirstSplice = true;
            core::LogFormat("INFO", "[StandaloneVV] first splice active at list %u/%u (mrt=%ux%u hdrState=0x%X depState=0x%X)",
                            insertPos, numLists, w, h, static_cast<unsigned>(colorState), static_cast<unsigned>(depState));
        } else if (isSimpleFancy && !g_LoggedFirstSfSplice) {
            g_LoggedFirstSfSplice = true;
            core::LogFormat("INFO", "[StandaloneSF] first Simple/Fancy splice active at pos %u/%u (%ux%u fmt=%s colorState=0x%X depState=0x%X invZ=%u)",
                            insertPos, numLists, w, h, DxgiFormatTag(colorRtvFmt),
                            static_cast<unsigned>(colorState), static_cast<unsigned>(depState), sfDepthInverted);
        }
        std::vector<ID3D12CommandList*> merged;
        merged.reserve(numLists + 1u);
        for (uint32_t i = 0u; i < insertPos; ++i) merged.push_back(lists[i]);
        merged.push_back(g_SpliceList[slot].Get());
        for (uint32_t i = insertPos; i < numLists; ++i) merged.push_back(lists[i]);
        g_OrigExecLists(self, static_cast<UINT>(merged.size()), merged.data());
        const uint64_t fv = ++g_NextFenceVal;
        if (SUCCEEDED(self->Signal(g_SpliceFence.Get(), fv))) g_SpliceFenceVal[slot] = fv;
    } else {
        g_OrigExecLists(self, numLists, lists);
    }
}

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* self, UINT sync, UINT flags) {
    if (g_InternalDepth == 0) {
        ScopedInternal guard;
        ID3D12Device* dev = nullptr;
        ID3D12CommandQueue* q = nullptr;
        HWND outHwnd = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_Mutex);
            DXGI_SWAP_CHAIN_DESC sd{};
            if (self && SUCCEEDED(self->GetDesc(&sd))) {
                g_SwapW = sd.BufferDesc.Width;
                g_SwapH = sd.BufferDesc.Height;
                outHwnd = sd.OutputWindow;
            }
            dev = g_Device; q = g_Queue;
            g_SplicedThisFrame       = false;
            g_GbufSeenThisFrame      = false;
            g_HdrSeenThisFrame       = false;
            g_TranslucentDepth       = nullptr;
            g_FirstForwardHdrList    = nullptr;
            g_SimpleSeenThisFrame    = false;
            g_SimpleExactSwap        = false;
            g_SimpleHandClearSeen    = false;
            g_SimpleMidListHandClear = false;
            g_SimpleSceneBindCount   = 0u;
            g_SimpleLastSceneList    = nullptr;
            g_SimplePrevSceneList    = nullptr;
            g_SimpleFirstHudList     = nullptr;
            g_HdrStateBeforeList.clear();
            g_DepthStateBeforeList.clear();
            g_SimpleResStateAfterList.clear();
            g_SimpleSceneLists.clear();
            g_SimpleStopLists.clear();
            ++g_FrameIndex;
        }
        PollGamepadMenuChord(outHwnd);
        if (dev && q) {
            render::HorizonRenderer::Instance().Initialize(dev, q, 0u);
            render::HorizonRenderer::Instance().SetSwapchainSize(g_SwapW, g_SwapH);
            bedrock::WorldHook::Instance().OnPresentTick();
            render::StandaloneOverlay::Instance().RenderOnPresent(dev, q, self);
        }
    }
    return g_OrigPresent(self, sync, flags);
}

void ResetSwapChainForResize() noexcept {
    render::StandaloneOverlay::Instance().OnBeforeResize();
    render::HorizonRenderer::Instance().OnBeforeResize();
    std::lock_guard<std::mutex> lk(g_Mutex);
    g_DeferredHdr = nullptr; g_OpaqueDepth = nullptr; g_TranslucentDepth = nullptr; g_FirstForwardHdrList = nullptr;
    g_GbufSeenThisFrame = false; g_HdrSeenThisFrame = false;
    g_TargetW = 0u; g_TargetH = 0u;
    g_LastLoggedHdr = nullptr; g_LastLoggedDepth = nullptr; g_LastLoggedW = 0u; g_LastLoggedH = 0u;

    g_SimpleColor = nullptr; g_SimpleDepth = nullptr;
    g_SimpleColorFmt = DXGI_FORMAT_UNKNOWN; g_SimpleDepthFmt = DXGI_FORMAT_UNKNOWN;
    g_SimpleW = 0u; g_SimpleH = 0u;
    g_SimpleSeenThisFrame = false; g_SimpleExactSwap = false;
    g_SimpleHandClearSeen = false; g_SimpleMidListHandClear = false;
    g_SimpleSceneBindCount = 0u;
    g_SimpleLastSceneList = nullptr; g_SimplePrevSceneList = nullptr; g_SimpleFirstHudList = nullptr;
    g_LastLoggedSfColor = nullptr; g_LastLoggedSfDepth = nullptr; g_LastLoggedSfW = 0u; g_LastLoggedSfH = 0u;

    g_ResStates.clear();
    g_DepthClearVal.clear();
    g_PromotedDepthOrigFmt.clear();
    g_HdrStateBeforeList.clear();
    g_DepthStateBeforeList.clear();
    g_SimpleResStateAfterList.clear();
    g_SimpleSceneLists.clear();
    g_SimpleStopLists.clear();
    core::SettingsManager::Instance().SetStandaloneModeInfo(core::StandalonePipelineMode::None, 0u, 0u, 0u, 0u);
}

HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* self, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    if (g_InternalDepth == 0) {
        ScopedInternal guard;
        ResetSwapChainForResize();
    }
    return g_OrigResizeBuffers(self, count, w, h, fmt, flags);
}

HRESULT STDMETHODCALLTYPE HookResizeBuffers1(
    IDXGISwapChain3* self, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags,
    const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue
) {
    if (g_InternalDepth == 0) {
        ScopedInternal guard;
        ResetSwapChainForResize();
    }
    return g_OrigResizeBuffers1(self, count, w, h, fmt, flags, pCreationNodeMask, ppPresentQueue);
}

void HookSwapChain(IDXGISwapChain* sc) {
    if (!sc || g_SwapHooked.exchange(true)) return;
    void** vtbl = *reinterpret_cast<void***>(sc);
    HookOne(vtbl[8],  reinterpret_cast<void*>(&HookPresent),       reinterpret_cast<void**>(&g_OrigPresent));
    HookOne(vtbl[13], reinterpret_cast<void*>(&HookResizeBuffers), reinterpret_cast<void**>(&g_OrigResizeBuffers));
    Microsoft::WRL::ComPtr<IDXGISwapChain3> sc3;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3) {
        void** vtbl3 = *reinterpret_cast<void***>(sc3.Get());
        HookOne(vtbl3[39], reinterpret_cast<void*>(&HookResizeBuffers1), reinterpret_cast<void**>(&g_OrigResizeBuffers1));
    }
}

void HookCmdQueue(IUnknown* unk, bool bindLive = true) {
    if (!unk) return;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
    if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&q))) && q && q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (bindLive && g_Queue == nullptr) g_Queue = q.Get();
        if (!g_QueueHooked.exchange(true)) {
            void** vtbl = *reinterpret_cast<void***>(q.Get());
            HookOne(vtbl[10], reinterpret_cast<void*>(&HookExecLists), reinterpret_cast<void**>(&g_OrigExecLists));
        }
    }
}

HRESULT STDMETHODCALLTYPE HookCreateCmdList(
    ID3D12Device* self, UINT mask, D3D12_COMMAND_LIST_TYPE type,
    ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso, REFIID riid, void** ppList
) {
    HRESULT hr = g_OrigCreateCmdList(self, mask, type, alloc, pso, riid, ppList);
    if (SUCCEEDED(hr) && ppList && *ppList && type == D3D12_COMMAND_LIST_TYPE_DIRECT && !g_ListHooked.exchange(true)) {
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cl;
        if (SUCCEEDED(static_cast<IUnknown*>(*ppList)->QueryInterface(IID_PPV_ARGS(&cl))) && cl) {
            void** vtbl = *reinterpret_cast<void***>(cl.Get());
            HookOne(vtbl[26], reinterpret_cast<void*>(&HookResourceBarrier), reinterpret_cast<void**>(&g_OrigResBarrier));
            HookOne(vtbl[46], reinterpret_cast<void*>(&HookOMSetRT),         reinterpret_cast<void**>(&g_OrigOMSetRT));
            HookOne(vtbl[47], reinterpret_cast<void*>(&HookClearDsv),        reinterpret_cast<void**>(&g_OrigClearDsv));
        }
    }
    return hr;
}

void BindLiveDevice(ID3D12Device* dev) noexcept {
    if (!dev || g_Device == dev) return;
    g_Device  = dev;
    g_RtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    QueryDeviceAdapterForEnv(dev);
}

void HookDevice(ID3D12Device* dev, bool bindLive = true) {
    if (!dev) return;
    if (bindLive) BindLiveDevice(dev);
    if (g_DeviceHooked.exchange(true)) return;
    void** vtbl = *reinterpret_cast<void***>(dev);
    HookOne(vtbl[12], reinterpret_cast<void*>(&HookCreateCmdList),      reinterpret_cast<void**>(&g_OrigCreateCmdList));
    HookOne(vtbl[20], reinterpret_cast<void*>(&HookCreateRtv),          reinterpret_cast<void**>(&g_OrigCreateRtv));
    HookOne(vtbl[21], reinterpret_cast<void*>(&HookCreateDsv),          reinterpret_cast<void**>(&g_OrigCreateDsv));
    HookOne(vtbl[24], reinterpret_cast<void*>(&HookCopyDescSimple),     reinterpret_cast<void**>(&g_OrigCopyDescSimple));
    HookOne(vtbl[27], reinterpret_cast<void*>(&HookCreateCommittedRes), reinterpret_cast<void**>(&g_OrigCreateCommittedRes));
    HookOne(vtbl[29], reinterpret_cast<void*>(&HookCreatePlacedRes),    reinterpret_cast<void**>(&g_OrigCreatePlacedRes));
}

HRESULT STDMETHODCALLTYPE HookCreateScCore(IDXGIFactory2* self, IUnknown* pDev, IUnknown* pWin, const DXGI_SWAP_CHAIN_DESC1* pDesc, IDXGIOutput* pOut, IDXGISwapChain1** ppSc) {
    HookCmdQueue(pDev);
    HRESULT hr = g_OrigCreateScCore(self, pDev, pWin, pDesc, pOut, ppSc);
    if (SUCCEEDED(hr) && ppSc && *ppSc) HookSwapChain(*ppSc);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateScHwnd(IDXGIFactory2* self, IUnknown* pDev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFs, IDXGIOutput* pOut, IDXGISwapChain1** ppSc) {
    HookCmdQueue(pDev);
    HRESULT hr = g_OrigCreateScHwnd(self, pDev, hwnd, pDesc, pFs, pOut, ppSc);
    if (SUCCEEDED(hr) && ppSc && *ppSc) HookSwapChain(*ppSc);
    return hr;
}

HRESULT WINAPI HookCreateDXGIFactory2(UINT flags, REFIID riid, void** ppFac) {
    HRESULT hr = g_OrigCreateFactory2(flags, riid, ppFac);
    if (SUCCEEDED(hr) && ppFac && *ppFac && !g_FactoryHooked.exchange(true)) {
        Microsoft::WRL::ComPtr<IDXGIFactory2> f2;
        if (SUCCEEDED(static_cast<IUnknown*>(*ppFac)->QueryInterface(IID_PPV_ARGS(&f2))) && f2) {
            void** vtbl = *reinterpret_cast<void***>(f2.Get());
            HookOne(vtbl[15], reinterpret_cast<void*>(&HookCreateScHwnd), reinterpret_cast<void**>(&g_OrigCreateScHwnd));
            HookOne(vtbl[16], reinterpret_cast<void*>(&HookCreateScCore), reinterpret_cast<void**>(&g_OrigCreateScCore));
        }
    }
    return hr;
}

HRESULT WINAPI HookD3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL lvl, REFIID riid, void** ppDev) {
    HRESULT hr = g_OrigCreateDevice(adapter, lvl, riid, ppDev);
    if (SUCCEEDED(hr) && ppDev && *ppDev) {
        Microsoft::WRL::ComPtr<ID3D12Device> dev;
        if (SUCCEEDED(static_cast<IUnknown*>(*ppDev)->QueryInterface(IID_PPV_ARGS(&dev))) && dev) {
            HookDevice(dev.Get());
        }
    }
    return hr;
}

} // namespace

StandaloneD3D12Hook& StandaloneD3D12Hook::Instance() noexcept {
    static StandaloneD3D12Hook* sInst = new StandaloneD3D12Hook();
    return *sInst;
}

bool StandaloneD3D12Hook::Install() noexcept {
    if (mInstalled.exchange(true, std::memory_order_acq_rel)) return true;
    MH_Initialize();

    HMODULE d3d12 = ::GetModuleHandleW(L"d3d12.dll");
    if (!d3d12) d3d12 = ::LoadLibraryW(L"d3d12.dll");
    HMODULE dxgi = ::GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = ::LoadLibraryW(L"dxgi.dll");

    bool ok = false;
    if (d3d12) ok |= HookOne(reinterpret_cast<void*>(::GetProcAddress(d3d12, "D3D12CreateDevice")), reinterpret_cast<void*>(&HookD3D12CreateDevice), reinterpret_cast<void**>(&g_OrigCreateDevice));
    if (dxgi)  ok |= HookOne(reinterpret_cast<void*>(::GetProcAddress(dxgi, "CreateDXGIFactory2")), reinterpret_cast<void*>(&HookCreateDXGIFactory2), reinterpret_cast<void**>(&g_OrigCreateFactory2));

    // Late-injection support (e.g. Steam Deck version.dll proxy): probe live COM vtables via a temporary dummy device/swapchain
    bool dummyOk = false;
    {
        ScopedInternal guard;
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = ::DefWindowProcW;
        wc.hInstance     = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = L"BedrockLOD_DummyD3D12";
        ::RegisterClassExW(&wc);
        HWND dummyHwnd = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
        Microsoft::WRL::ComPtr<IDXGIFactory4> fac;
        Microsoft::WRL::ComPtr<ID3D12Device> dev;
        if (SUCCEEDED(::CreateDXGIFactory1(IID_PPV_ARGS(&fac))) && fac &&
            SUCCEEDED(::D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))) && dev) {
            HookDevice(dev.Get(), false);
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
            if (SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) && q) {
                HookCmdQueue(q.Get(), false);
                Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
                Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cl;
                if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) && alloc &&
                    SUCCEEDED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl))) && cl) {
                    if (!g_ListHooked.exchange(true)) {
                        void** cv = *reinterpret_cast<void***>(cl.Get());
                        HookOne(cv[26], reinterpret_cast<void*>(&HookResourceBarrier), reinterpret_cast<void**>(&g_OrigResBarrier));
                        HookOne(cv[46], reinterpret_cast<void*>(&HookOMSetRT),         reinterpret_cast<void**>(&g_OrigOMSetRT));
                        HookOne(cv[47], reinterpret_cast<void*>(&HookClearDsv),        reinterpret_cast<void**>(&g_OrigClearDsv));
                    }
                    cl->Close();
                }
                if (dummyHwnd != nullptr) {
                    DXGI_SWAP_CHAIN_DESC1 sd{};
                    sd.Width = 16u; sd.Height = 16u;
                    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    sd.SampleDesc.Count = 1u;
                    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                    sd.BufferCount = 2u;
                    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                    Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
                    if (SUCCEEDED(fac->CreateSwapChainForHwnd(q.Get(), dummyHwnd, &sd, nullptr, nullptr, &sc1)) && sc1) {
                        HookSwapChain(sc1.Get());
                        dummyOk = true;
                    }
                }
            }
        }
        if (dummyHwnd != nullptr) ::DestroyWindow(dummyHwnd);
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
    }
    ok |= dummyOk;
    core::LogFormat("INFO", "[StandaloneD3D12Hook] Installed standalone Vibrant Visuals + Simple/Fancy D3D12 hooks (ok=%d dummyVtbl=%d)", ok ? 1 : 0, dummyOk ? 1 : 0);
    return ok;
}

void StandaloneD3D12Hook::ResetTargets() noexcept {
    if (g_SpliceFence && g_SpliceEvent && g_NextFenceVal > g_SpliceFence->GetCompletedValue()) {
        g_SpliceFence->SetEventOnCompletion(g_NextFenceVal, g_SpliceEvent);
        WaitForSingleObject(g_SpliceEvent, 500u);
    }
    std::lock_guard<std::mutex> lk(g_Mutex);
    g_DeferredHdr            = nullptr;
    g_OpaqueDepth            = nullptr;
    g_TranslucentDepth       = nullptr;
    g_FirstForwardHdrList    = nullptr;
    g_GbufSeenThisFrame      = false;
    g_HdrSeenThisFrame       = false;
    g_SplicedThisFrame       = false;
    g_TargetW                = 0u;
    g_TargetH                = 0u;
    g_SimpleColor            = nullptr;
    g_SimpleDepth            = nullptr;
    g_SimpleColorFmt         = DXGI_FORMAT_UNKNOWN;
    g_SimpleDepthFmt         = DXGI_FORMAT_UNKNOWN;
    g_SimpleW                = 0u;
    g_SimpleH                = 0u;
    g_SimpleSeenThisFrame    = false;
    g_SimpleExactSwap        = false;
    g_SimpleHandClearSeen    = false;
    g_SimpleMidListHandClear = false;
    g_SimpleSceneBindCount   = 0u;
    g_SimpleLastSceneList    = nullptr;
    g_SimplePrevSceneList    = nullptr;
    g_SimpleFirstHudList     = nullptr;
    g_HdrStateBeforeList.clear();
    g_DepthStateBeforeList.clear();
    g_SimpleResStateAfterList.clear();
    g_SimpleSceneLists.clear();
    g_SimpleStopLists.clear();
    core::SettingsManager::Instance().SetStandaloneModeInfo(core::StandalonePipelineMode::None, 0u, 0u, 0u, 0u);
}

void StandaloneD3D12Hook::Uninstall() noexcept {
    if (!mInstalled.exchange(false, std::memory_order_acq_rel)) return;
    if (core::IsProcessTerminating()) {
        render::StandaloneOverlay::Instance().Shutdown(true);
        return;
    }
    if (g_SpliceFence && g_SpliceEvent && g_NextFenceVal > g_SpliceFence->GetCompletedValue()) {
        g_SpliceFence->SetEventOnCompletion(g_NextFenceVal, g_SpliceEvent);
        WaitForSingleObject(g_SpliceEvent, 500u);
    }
    render::StandaloneOverlay::Instance().Shutdown(false);
    if (g_SfCbUpload && g_SfMappedCb) {
        g_SfCbUpload->Unmap(0u, nullptr);
        g_SfMappedCb = nullptr;
    }
    g_SfCbUpload.Reset();
    g_SfRtvHeap.Reset();
    g_SfSrvHeap.Reset();
    g_SfCompPsos.clear();
    g_SfCompRootSig.Reset();
    for (uint32_t i = 0u; i < kSpliceSlots; ++i) { g_SpliceList[i].Reset(); g_SpliceAlloc[i].Reset(); }
    g_SpliceFence.Reset();
    if (g_SpliceEvent) { CloseHandle(g_SpliceEvent); g_SpliceEvent = nullptr; }
}

} // namespace bedrocklod::d3d12

extern "C" __declspec(dllexport) int BedrockLOD_CompositeSimpleFancy(
    ID3D12Device*              dev,
    ID3D12GraphicsCommandList* cmdList,
    uint32_t                   slot,
    ID3D12Resource*            colorTarget,
    uint32_t                   colorRtvFmt,
    uint32_t                   colorState,
    ID3D12Resource*            nativeDepth,
    uint32_t                   nativeDepthState,
    const BedrockLodOutputsV1* rout,
    uint32_t                   width,
    uint32_t                   height,
    uint32_t                   depthInverted
) {
    if (!dev || !cmdList || !colorTarget || !nativeDepth || !rout) return 0;
    return bedrocklod::d3d12::RecordSimpleFancyComposite(
        dev,
        cmdList,
        slot,
        colorTarget,
        static_cast<DXGI_FORMAT>(colorRtvFmt),
        static_cast<D3D12_RESOURCE_STATES>(colorState),
        nativeDepth,
        static_cast<D3D12_RESOURCE_STATES>(nativeDepthState),
        *rout,
        width,
        height,
        depthInverted
    ) ? 1 : 0;
}
