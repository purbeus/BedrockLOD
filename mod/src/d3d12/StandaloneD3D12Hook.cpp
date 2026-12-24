#include "d3d12/StandaloneD3D12Hook.h"
#include "core/LogDir.h"
#include "core/Logger.h"
#include "render/HorizonRenderer.h"
#include "render/StandaloneOverlay.h"

#include <MinHook.h>
#include <d3d12.h>
#include <dxgi1_4.h>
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

// Tracked Vibrant Visuals targets for CMD[70] HDR splice
ID3D12Resource* g_DeferredHdr  = nullptr; // R11G11B10_FLOAT with UAV
ID3D12Resource* g_OpaqueDepth  = nullptr; // R24G8_TYPELESS / D24S8
uint32_t        g_TargetW      = 0u;
uint32_t        g_TargetH      = 0u;
uint32_t        g_FrameIndex   = 0u;

Microsoft::WRL::ComPtr<ID3D12CommandAllocator>    g_SpliceAlloc[3];
Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> g_SpliceList[3];
Microsoft::WRL::ComPtr<ID3D12Fence>               g_SpliceFence;
HANDLE                                            g_SpliceEvent = nullptr;
uint64_t                                          g_SpliceFenceVal[3]{};
uint64_t                                          g_NextFenceVal = 0ull;
bool                                              g_SplicedThisFrame = false;

std::unordered_map<SIZE_T, ID3D12Resource*> g_RtvMap;
std::unordered_map<SIZE_T, ID3D12Resource*> g_DsvMap;

std::atomic<bool> g_FactoryHooked{ false }, g_DeviceHooked{ false }, g_QueueHooked{ false }, g_ListHooked{ false }, g_SwapHooked{ false };

using FnD3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using FnCreateDXGIFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);
using FnCreateSwapChainForCoreWnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
using FnCreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using FnCreateCmdList = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
using FnCreateRtv = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using FnCreateDsv = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using FnOMSetRT = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using FnExecLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using FnPresent = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using FnResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

FnD3D12CreateDevice         g_OrigCreateDevice = nullptr;
FnCreateDXGIFactory2        g_OrigCreateFactory2 = nullptr;
FnCreateSwapChainForCoreWnd g_OrigCreateScCore = nullptr;
FnCreateSwapChainForHwnd    g_OrigCreateScHwnd = nullptr;
FnCreateCmdList             g_OrigCreateCmdList = nullptr;
FnCreateRtv                 g_OrigCreateRtv = nullptr;
FnCreateDsv                 g_OrigCreateDsv = nullptr;
FnOMSetRT                   g_OrigOMSetRT = nullptr;
FnExecLists                 g_OrigExecLists = nullptr;
FnPresent                   g_OrigPresent = nullptr;
FnResizeBuffers             g_OrigResizeBuffers = nullptr;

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
    for (int i = 0; i < 3; ++i) {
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

void STDMETHODCALLTYPE HookOMSetRT(
    ID3D12GraphicsCommandList* self, UINT numRtvs, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
    BOOL singleRange, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv
) {
    g_OrigOMSetRT(self, numRtvs, rtvs, singleRange, dsv);
    if (g_InternalDepth > 0 || numRtvs == 0u || !rtvs || !dsv) return;
    std::lock_guard<std::mutex> lk(g_Mutex);
    auto rit = g_RtvMap.find(rtvs[0].ptr);
    auto dit = g_DsvMap.find(dsv->ptr);
    if (rit != g_RtvMap.end() && dit != g_DsvMap.end() && rit->second && dit->second) {
        const auto rd = rit->second->GetDesc();
        const auto dd = dit->second->GetDesc();
        // Identify Vibrant Visuals deferredHdr (R11G11B10_FLOAT bound with matching opaqueDepth)
        if (rd.Format == DXGI_FORMAT_R11G11B10_FLOAT && rd.Width >= 640u && rd.Height >= 360u &&
            rd.Width == dd.Width && rd.Height == dd.Height) {
            g_DeferredHdr = rit->second;
            g_OpaqueDepth = dit->second;
            g_TargetW     = static_cast<uint32_t>(rd.Width);
            g_TargetH     = rd.Height;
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
    uint32_t w = 0u, h = 0u;
    bool shouldSplice = false;
    {
        std::lock_guard<std::mutex> lk(g_Mutex);
        if (!g_Queue) g_Queue = self;
        if (!g_SplicedThisFrame && numLists >= 24u && g_Device && g_DeferredHdr && g_OpaqueDepth && g_TargetW > 0u) {
            dev = g_Device; hdr = g_DeferredHdr; dep = g_OpaqueDepth; w = g_TargetW; h = g_TargetH;
            g_SplicedThisFrame = true;
            shouldSplice = true;
        }
    }

    if (!shouldSplice) {
        g_OrigExecLists(self, numLists, lists);
        return;
    }

    // Splice BedrockLOD cleanly at the deferred->forward boundary (~70% of batch, right after VV CMD[70] SSR Composite)
    ScopedInternal guard;
    if (!EnsureSpliceLists(dev)) {
        g_OrigExecLists(self, numLists, lists);
        return;
    }

    const uint32_t slot = g_FrameIndex % 3u;
    if (g_SpliceFenceVal[slot] > 0ull && g_SpliceFence->GetCompletedValue() < g_SpliceFenceVal[slot]) {
        g_SpliceFence->SetEventOnCompletion(g_SpliceFenceVal[slot], g_SpliceEvent);
        WaitForSingleObject(g_SpliceEvent, 100u);
    }

    bool splicedOk = false;
    if (SUCCEEDED(g_SpliceAlloc[slot]->Reset()) && SUCCEEDED(g_SpliceList[slot]->Reset(g_SpliceAlloc[slot].Get(), nullptr))) {
        BedrockLodRenderContextV1 rctx{};
        rctx.structSize = sizeof(BedrockLodRenderContextV1);
        rctx.abiVersion = BEDROCK_MOD_INTEROP_ABI_V1;
        rctx.outputWidth = w; rctx.outputHeight = h;
        rctx.frameIndex = g_FrameIndex; rctx.d3d12YDown = 1u;
        rctx.nativeOpaqueDepth = dep;

        BedrockLodOutputsV1 rout{};
        if (render::HorizonRenderer::Instance().RecordLodPasses(dev, g_SpliceList[slot].Get(), rctx, rout, false)) {
            render::HorizonRenderer::Instance().RecordStandaloneComposite(
                g_SpliceList[slot].Get(), hdr, D3D12_RESOURCE_STATE_RENDER_TARGET,
                dep, D3D12_RESOURCE_STATE_DEPTH_WRITE, w, h
            );
            splicedOk = SUCCEEDED(g_SpliceList[slot]->Close());
        } else {
            g_SpliceList[slot]->Close();
        }
    }

    if (splicedOk) {
        const uint32_t splitIdx = std::min<uint32_t>(numLists, (numLists * 7u) / 10u);
        std::vector<ID3D12CommandList*> merged;
        merged.reserve(numLists + 1u);
        for (uint32_t i = 0u; i < splitIdx; ++i) merged.push_back(lists[i]);
        merged.push_back(g_SpliceList[slot].Get());
        for (uint32_t i = splitIdx; i < numLists; ++i) merged.push_back(lists[i]);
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
            dev = g_Device; q = g_Queue;
            g_SplicedThisFrame = false;
            ++g_FrameIndex;
        }
        if (dev && q) {
            render::HorizonRenderer::Instance().Initialize(dev, q, 0u);
            render::StandaloneOverlay::Instance().RenderOnPresent(dev, q, self);
        }
    }
    return g_OrigPresent(self, sync, flags);
}

HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* self, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    if (g_InternalDepth == 0) {
        ScopedInternal guard;
        render::StandaloneOverlay::Instance().OnBeforeResize();
        render::HorizonRenderer::Instance().OnBeforeResize();
        std::lock_guard<std::mutex> lk(g_Mutex);
        g_DeferredHdr = nullptr; g_OpaqueDepth = nullptr; g_TargetW = 0u; g_TargetH = 0u;
    }
    return g_OrigResizeBuffers(self, count, w, h, fmt, flags);
}

void HookSwapChain(IDXGISwapChain* sc) {
    if (!sc || g_SwapHooked.exchange(true)) return;
    void** vtbl = *reinterpret_cast<void***>(sc);
    HookOne(vtbl[8],  reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&g_OrigPresent));
    HookOne(vtbl[13], reinterpret_cast<void*>(&HookResizeBuffers), reinterpret_cast<void**>(&g_OrigResizeBuffers));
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
            HookOne(vtbl[46], reinterpret_cast<void*>(&HookOMSetRT), reinterpret_cast<void**>(&g_OrigOMSetRT));
        }
    }
    return hr;
}

void HookDevice(ID3D12Device* dev) {
    if (!dev || g_DeviceHooked.exchange(true)) return;
    g_Device = dev;
    void** vtbl = *reinterpret_cast<void***>(dev);
    HookOne(vtbl[12], reinterpret_cast<void*>(&HookCreateCmdList), reinterpret_cast<void**>(&g_OrigCreateCmdList));
    HookOne(vtbl[20], reinterpret_cast<void*>(&HookCreateRtv),     reinterpret_cast<void**>(&g_OrigCreateRtv));
    HookOne(vtbl[21], reinterpret_cast<void*>(&HookCreateDsv),     reinterpret_cast<void**>(&g_OrigCreateDsv));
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

void StandaloneD3D12Hook::Uninstall() noexcept {
    if (!mInstalled.exchange(false, std::memory_order_acq_rel)) return;
    if (core::IsProcessTerminating()) {
        render::StandaloneOverlay::Instance().Shutdown(true);
        return;
    }
    render::StandaloneOverlay::Instance().Shutdown(false);
    for (int i = 0; i < 3; ++i) { g_SpliceList[i].Reset(); g_SpliceAlloc[i].Reset(); }
    g_SpliceFence.Reset();
    if (g_SpliceEvent) { CloseHandle(g_SpliceEvent); g_SpliceEvent = nullptr; }
}

} // namespace bedrocklod::d3d12
