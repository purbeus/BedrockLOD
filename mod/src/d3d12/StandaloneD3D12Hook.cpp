#include "d3d12/StandaloneD3D12Hook.h"
#include "bedrock/WorldHook.h"
#include "core/LogDir.h"
#include "core/Logger.h"
#include "render/HorizonRenderer.h"
#include "render/StandaloneOverlay.h"

#include <MinHook.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>

namespace bedrocklod::d3d12 {
namespace {

thread_local int g_InternalDepth = 0;
struct ScopedInternal {
    ScopedInternal() noexcept { ++g_InternalDepth; }
    ~ScopedInternal() noexcept { --g_InternalDepth; }
};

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

static constexpr uint32_t                         kSpliceSlots = 4u;
Microsoft::WRL::ComPtr<ID3D12CommandAllocator>    g_SpliceAlloc[kSpliceSlots];
Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> g_SpliceList[kSpliceSlots];
Microsoft::WRL::ComPtr<ID3D12Fence>               g_SpliceFence;
HANDLE                                            g_SpliceEvent = nullptr;
uint64_t                                          g_SpliceFenceVal[kSpliceSlots]{};
uint64_t                                          g_NextFenceVal = 0ull;
bool                                              g_SplicedThisFrame = false;

std::unordered_map<SIZE_T, ID3D12Resource*>             g_RtvMap;
std::unordered_map<SIZE_T, ID3D12Resource*>             g_DsvMap;
std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES> g_ResStates;
std::unordered_map<ID3D12GraphicsCommandList*, D3D12_RESOURCE_STATES> g_HdrStateBeforeList;
std::unordered_map<ID3D12GraphicsCommandList*, D3D12_RESOURCE_STATES> g_DepthStateBeforeList;

std::atomic<bool> g_FactoryHooked{ false }, g_DeviceHooked{ false }, g_QueueHooked{ false }, g_ListHooked{ false }, g_SwapHooked{ false };

using FnD3D12CreateDevice         = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using FnCreateDXGIFactory2        = HRESULT(WINAPI*)(UINT, REFIID, void**);
using FnCreateSwapChainForCoreWnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
using FnCreateSwapChainForHwnd    = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using FnCreateCmdList             = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
using FnCreateRtv                 = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using FnCreateDsv                 = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using FnCopyDescSimple            = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using FnResourceBarrier           = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
using FnOMSetRT                   = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using FnExecLists                 = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using FnPresent                   = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using FnResizeBuffers             = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using FnResizeBuffers1            = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);

FnD3D12CreateDevice         g_OrigCreateDevice   = nullptr;
FnCreateDXGIFactory2        g_OrigCreateFactory2 = nullptr;
FnCreateSwapChainForCoreWnd g_OrigCreateScCore   = nullptr;
FnCreateSwapChainForHwnd    g_OrigCreateScHwnd   = nullptr;
FnCreateCmdList             g_OrigCreateCmdList  = nullptr;
FnCreateRtv                 g_OrigCreateRtv      = nullptr;
FnCreateDsv                 g_OrigCreateDsv      = nullptr;
FnCopyDescSimple            g_OrigCopyDescSimple = nullptr;
FnResourceBarrier           g_OrigResBarrier     = nullptr;
FnOMSetRT                   g_OrigOMSetRT        = nullptr;
FnExecLists                 g_OrigExecLists      = nullptr;
FnPresent                   g_OrigPresent        = nullptr;
FnResizeBuffers             g_OrigResizeBuffers  = nullptr;
FnResizeBuffers1            g_OrigResizeBuffers1 = nullptr;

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

void STDMETHODCALLTYPE HookCreateRtv(ID3D12Device* self, ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    g_OrigCreateRtv(self, res, d, h);
    if (g_InternalDepth > 0 || !res) return;
    std::lock_guard<std::mutex> lk(g_Mutex);
    g_RtvMap[h.ptr] = res;
}

void STDMETHODCALLTYPE HookCreateDsv(ID3D12Device* self, ID3D12Resource* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    g_OrigCreateDsv(self, res, d, h);
    if (g_InternalDepth > 0 || !res) return;
    std::lock_guard<std::mutex> lk(g_Mutex);
    g_DsvMap[h.ptr] = res;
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
    auto& mp = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV) ? g_RtvMap : g_DsvMap;
    for (UINT i = 0u; i < count; ++i) {
        auto it = mp.find(src.ptr + static_cast<SIZE_T>(i) * step);
        if (it != mp.end()) mp[dst.ptr + static_cast<SIZE_T>(i) * step] = it->second;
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
            g_ResStates[r] = barriers[i].Transition.StateAfter;
        }
    }
}

void STDMETHODCALLTYPE HookOMSetRT(
    ID3D12GraphicsCommandList* self, UINT numRtvs, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
    BOOL singleRange, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv
) {
    g_OrigOMSetRT(self, numRtvs, rtvs, singleRange, dsv);
    if (g_InternalDepth > 0 || numRtvs == 0u || !rtvs || !dsv) return;
    std::lock_guard<std::mutex> lk(g_Mutex);
    auto dit = g_DsvMap.find(dsv->ptr);
    if (dit == g_DsvMap.end() || !dit->second) return;
    ID3D12Resource* dsvRes = dit->second;
    const auto dd = dsvRes->GetDesc();

    auto lookupRtv = [&](UINT idx) noexcept -> ID3D12Resource* {
        const SIZE_T ptr = singleRange ? (rtvs[0].ptr + static_cast<SIZE_T>(idx) * g_RtvStep) : rtvs[idx].ptr;
        auto it = g_RtvMap.find(ptr);
        return (it != g_RtvMap.end()) ? it->second : nullptr;
    };

    // 1. Lock g_OpaqueDepth strictly from Vibrant Visuals' 3-MRT G-Buffer pass:
    //    RT0=R16G16B16A16_UINT, RT1=R8G8B8A8_UNORM, RT2=R16G16B16A16_FLOAT + matching-size DSV (>= 640x360).
    if (numRtvs == 3u) {
        ID3D12Resource* r0 = lookupRtv(0u);
        ID3D12Resource* r1 = lookupRtv(1u);
        ID3D12Resource* r2 = lookupRtv(2u);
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
                    g_OpaqueDepth       = dsvRes;
                    g_GbufSeenThisFrame = true;
                    g_TargetW           = w32;
                    g_TargetH           = d0.Height;
                } else if (dsvRes != g_OpaqueDepth) {
                    // 2nd 3-MRT pass is Translucent Prepass: preserve g_OpaqueDepth and capture translucentDepth separately!
                    g_TranslucentDepth  = dsvRes;
                }
            }
        }
        return;
    }

    // 2. Lock g_DeferredHdr & g_FirstForwardHdrList ONLY when numRtvs == 1 (rejecting numRtvs==2 ItemInHandForwardPBR),
    //    RT0 == R11G11B10_FLOAT, matching MRT dims, and dsv == g_OpaqueDepth (rejecting handDepth ping-pong!).
    if (numRtvs == 1u && g_GbufSeenThisFrame && g_OpaqueDepth != nullptr && dsvRes == g_OpaqueDepth) {
        ID3D12Resource* r0 = lookupRtv(0u);
        if (r0) {
            const auto rd = r0->GetDesc();
            if (rd.Format == DXGI_FORMAT_R11G11B10_FLOAT &&
                static_cast<uint32_t>(rd.Width) == g_TargetW && rd.Height == g_TargetH) {
                g_DeferredHdr      = r0;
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
                    core::LogFormat("INFO", "[StandaloneVV] locked deferredHdr=%p opaqueDepth=%p mrt=%ux%u (swap=%ux%u)",
                                    static_cast<void*>(g_DeferredHdr), static_cast<void*>(g_OpaqueDepth),
                                    g_TargetW, g_TargetH, g_SwapW, g_SwapH);
                }
            }
        }
    }
}

void STDMETHODCALLTYPE HookExecLists(ID3D12CommandQueue* self, UINT numLists, ID3D12CommandList* const* lists) {
    if (g_InternalDepth > 0 || self->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        g_OrigExecLists(self, numLists, lists);
        return;
    }

    ID3D12Device* dev = nullptr;
    ID3D12Resource* hdr = nullptr;
    ID3D12Resource* dep = nullptr;
    ID3D12Resource* transDep = nullptr;
    ID3D12GraphicsCommandList* targetList = nullptr;
    D3D12_RESOURCE_STATES hdrState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_STATES depState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    uint32_t w = 0u, h = 0u;
    uint32_t spliceIdx = UINT32_MAX;
    bool shouldSplice = false;
    {
        std::lock_guard<std::mutex> lk(g_Mutex);
        if (!g_Queue) g_Queue = self;
        if (!g_SplicedThisFrame && numLists >= 16u && g_Device &&
            g_GbufSeenThisFrame && g_HdrSeenThisFrame &&
            g_DeferredHdr && g_OpaqueDepth && g_TargetW > 0u &&
            g_FirstForwardHdrList != nullptr) {
            // Locate exact command list where forward PBR begins on deferredHdr (never blind-splice at 70%!)
            for (uint32_t i = 0u; i < numLists; ++i) {
                if (lists[i] == g_FirstForwardHdrList) { spliceIdx = i; targetList = g_FirstForwardHdrList; break; }
            }
            if (spliceIdx != UINT32_MAX) {
                dev = g_Device; hdr = g_DeferredHdr; dep = g_OpaqueDepth; transDep = g_TranslucentDepth;
                w = g_TargetW; h = g_TargetH;
                if (auto it = g_HdrStateBeforeList.find(targetList); it != g_HdrStateBeforeList.end()) {
                    hdrState = it->second;
                } else if (auto st = g_ResStates.find(hdr); st != g_ResStates.end()) {
                    hdrState = st->second;
                }
                if (auto it = g_DepthStateBeforeList.find(targetList); it != g_DepthStateBeforeList.end()) {
                    depState = it->second;
                } else if (auto st = g_ResStates.find(dep); st != g_ResStates.end()) {
                    depState = st->second;
                }
                g_SplicedThisFrame = true;
                shouldSplice = true;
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
            core::LogWarn("[StandaloneVV] Splice fence wait timed out; skipping frame to protect in-flight allocator.");
            g_OrigExecLists(self, numLists, lists);
            return;
        }
    }

    bool splicedOk = false;
    if (SUCCEEDED(g_SpliceAlloc[slot]->Reset()) && SUCCEEDED(g_SpliceList[slot]->Reset(g_SpliceAlloc[slot].Get(), nullptr))) {
        BedrockLodRenderContextV1 rctx{};
        rctx.structSize = sizeof(BedrockLodRenderContextV1);
        rctx.abiVersion = BEDROCK_MOD_INTEROP_ABI_V1;
        rctx.outputWidth = w; rctx.outputHeight = h;
        rctx.frameIndex = g_FrameIndex; rctx.d3d12YDown = 1u;
        rctx.nativeOpaqueDepth      = dep;
        rctx.nativeTranslucentDepth = (transDep != nullptr) ? transDep : dep;

        const D3D12_RESOURCE_STATES kDepSrvState =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (depState != kDepSrvState) {
            D3D12_RESOURCE_BARRIER dToSrv{};
            dToSrv.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            dToSrv.Transition.pResource   = dep;
            dToSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            dToSrv.Transition.StateBefore = depState;
            dToSrv.Transition.StateAfter  = kDepSrvState;
            g_SpliceList[slot]->ResourceBarrier(1u, &dToSrv);
        }

        BedrockLodOutputsV1 rout{};
        bool recordedGpuWork = false;
        const bool hasValid = render::HorizonRenderer::Instance().RecordLodPasses(
            dev, g_SpliceList[slot].Get(), rctx, rout, false, &recordedGpuWork
        );
        if (hasValid) {
            render::HorizonRenderer::Instance().RecordStandaloneComposite(
                g_SpliceList[slot].Get(), hdr, hdrState, dep, kDepSrvState, w, h
            );
        }

        if (depState != kDepSrvState) {
            D3D12_RESOURCE_BARRIER dRestore{};
            dRestore.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            dRestore.Transition.pResource   = dep;
            dRestore.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            dRestore.Transition.StateBefore = kDepSrvState;
            dRestore.Transition.StateAfter  = depState;
            g_SpliceList[slot]->ResourceBarrier(1u, &dRestore);
        }
        if (hasValid || recordedGpuWork) {
            splicedOk = SUCCEEDED(g_SpliceList[slot]->Close());
        } else {
            g_SpliceList[slot]->Close();
        }
    }

    if (splicedOk) {
        if (!g_LoggedFirstSplice) {
            g_LoggedFirstSplice = true;
            core::LogFormat("INFO", "[StandaloneVV] first splice active at list %u/%u (mrt=%ux%u hdrState=0x%X depState=0x%X)",
                            spliceIdx, numLists, w, h, static_cast<unsigned>(hdrState), static_cast<unsigned>(depState));
        }
        std::vector<ID3D12CommandList*> merged;
        merged.reserve(numLists + 1u);
        for (uint32_t i = 0u; i < spliceIdx; ++i) merged.push_back(lists[i]);
        merged.push_back(g_SpliceList[slot].Get());
        for (uint32_t i = spliceIdx; i < numLists; ++i) merged.push_back(lists[i]);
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
        {
            std::lock_guard<std::mutex> lk(g_Mutex);
            DXGI_SWAP_CHAIN_DESC sd{};
            if (self && SUCCEEDED(self->GetDesc(&sd))) {
                g_SwapW = sd.BufferDesc.Width;
                g_SwapH = sd.BufferDesc.Height;
            }
            dev = g_Device; q = g_Queue;
            g_SplicedThisFrame    = false;
            g_GbufSeenThisFrame   = false;
            g_HdrSeenThisFrame    = false;
            g_TranslucentDepth    = nullptr;
            g_FirstForwardHdrList = nullptr;
            g_HdrStateBeforeList.clear();
            g_DepthStateBeforeList.clear();
            ++g_FrameIndex;
        }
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
    g_ResStates.clear();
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

void HookCmdQueue(IUnknown* unk) {
    if (!unk || g_QueueHooked.load()) return;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
    if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&q))) && q && q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (!g_QueueHooked.exchange(true)) {
            g_Queue = q.Get();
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
        }
    }
    return hr;
}

void HookDevice(ID3D12Device* dev) {
    if (!dev || g_DeviceHooked.exchange(true)) return;
    g_Device  = dev;
    g_RtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    void** vtbl = *reinterpret_cast<void***>(dev);
    HookOne(vtbl[12], reinterpret_cast<void*>(&HookCreateCmdList),  reinterpret_cast<void**>(&g_OrigCreateCmdList));
    HookOne(vtbl[20], reinterpret_cast<void*>(&HookCreateRtv),      reinterpret_cast<void**>(&g_OrigCreateRtv));
    HookOne(vtbl[21], reinterpret_cast<void*>(&HookCreateDsv),      reinterpret_cast<void**>(&g_OrigCreateDsv));
    HookOne(vtbl[24], reinterpret_cast<void*>(&HookCopyDescSimple), reinterpret_cast<void**>(&g_OrigCopyDescSimple));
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
    core::LogFormat("INFO", "[StandaloneD3D12Hook] Installed standalone Vibrant Visuals D3D12 hooks (ok=%d)", ok ? 1 : 0);
    return ok;
}

void StandaloneD3D12Hook::ResetTargets() noexcept {
    if (g_SpliceFence && g_SpliceEvent && g_NextFenceVal > g_SpliceFence->GetCompletedValue()) {
        g_SpliceFence->SetEventOnCompletion(g_NextFenceVal, g_SpliceEvent);
        WaitForSingleObject(g_SpliceEvent, 500u);
    }
    std::lock_guard<std::mutex> lk(g_Mutex);
    g_DeferredHdr         = nullptr;
    g_OpaqueDepth         = nullptr;
    g_TranslucentDepth    = nullptr;
    g_FirstForwardHdrList = nullptr;
    g_GbufSeenThisFrame   = false;
    g_HdrSeenThisFrame    = false;
    g_SplicedThisFrame    = false;
    g_TargetW             = 0u;
    g_TargetH             = 0u;
    g_HdrStateBeforeList.clear();
    g_DepthStateBeforeList.clear();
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
    for (uint32_t i = 0u; i < kSpliceSlots; ++i) { g_SpliceList[i].Reset(); g_SpliceAlloc[i].Reset(); }
    g_SpliceFence.Reset();
    if (g_SpliceEvent) { CloseHandle(g_SpliceEvent); g_SpliceEvent = nullptr; }
}

} // namespace bedrocklod::d3d12
