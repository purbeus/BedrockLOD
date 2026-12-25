#include "render/StandaloneOverlay.h"
#include "core/Logger.h"
#include "render/HorizonRenderer.h"

#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"

#include <algorithm>
#include <cmath>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace bedrocklod::render {
namespace {

void UiText(const char* t) { if (t) ImGui::TextUnformatted(t); }
void UiTextColored(float r, float g, float b, float a, const char* t) { if (t) ImGui::TextColored(ImVec4(r, g, b, a), "%s", t); }
void UiTextDisabled(const char* t) { if (t) ImGui::TextDisabled("%s", t); }
void UiSeparator() { ImGui::Separator(); }
void UiSameLine() { ImGui::SameLine(); }
void UiProgressBar(float frac, const char* ov) { ImGui::ProgressBar(frac, ImVec2(-1.0f, 0.0f), ov); }
int  UiCheckbox(const char* lbl, int* v) {
    if (!lbl || !v) return 0;
    bool b = (*v != 0);
    bool ch = ImGui::Checkbox(lbl, &b);
    *v = b ? 1 : 0;
    return ch ? 1 : 0;
}
int UiSliderInt(const char* lbl, int* v, int mn, int mx) { return (lbl && v && ImGui::SliderInt(lbl, v, mn, mx)) ? 1 : 0; }
int UiSliderFloat(const char* lbl, float* v, float mn, float mx, const char* fmt) { return (lbl && v && ImGui::SliderFloat(lbl, v, mn, mx, fmt ? fmt : "%.2f")) ? 1 : 0; }
int UiCombo(const char* lbl, int* cur, const char* const* items, int cnt) { return (lbl && cur && items && cnt > 0 && ImGui::Combo(lbl, cur, items, cnt)) ? 1 : 0; }
int UiButton(const char* lbl) { return (lbl && ImGui::Button(lbl)) ? 1 : 0; }
int UiCollapsingHeader(const char* lbl) { return (lbl && ImGui::CollapsingHeader(lbl)) ? 1 : 0; }

const BedrockLodUiApiV1 kStandaloneUiApi{
    sizeof(BedrockLodUiApiV1), BEDROCK_MOD_INTEROP_ABI_V1,
    &UiText, &UiTextColored, &UiTextDisabled, &UiSeparator, &UiSameLine, &UiProgressBar,
    &UiCheckbox, &UiSliderInt, &UiSliderFloat, &UiCombo, &UiButton, &UiCollapsingHeader
};

} // namespace

StandaloneOverlay& StandaloneOverlay::Instance() noexcept {
    static StandaloneOverlay* sInst = new StandaloneOverlay();
    return *sInst;
}

void StandaloneOverlay::SetVisible(bool visible) noexcept {
    const bool prev = mVisible.exchange(visible, std::memory_order_acq_rel);
    if (visible == prev) return;
    if (visible) {
        ClipCursor(nullptr);
        while (mAddedCursorShows < 8) {
            const int cnt = ShowCursor(TRUE);
            ++mAddedCursorShows;
            if (cnt >= 0) break;
        }
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    } else {
        while (mAddedCursorShows > 0) {
            ShowCursor(FALSE);
            --mAddedCursorShows;
        }
    }
}

LRESULT CALLBACK StandaloneOverlay::HookWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto& self = Instance();
    if (!self.mVisible.load(std::memory_order_acquire) && self.mAddedCursorShows > 0) {
        while (self.mAddedCursorShows > 0) {
            ShowCursor(FALSE);
            --self.mAddedCursorShows;
        }
    }

    // F9 only flips an atomic flag (never creates ImGui/D3D12 objects on WndProc thread!)
    if (msg == WM_KEYDOWN && wp == VK_F9 && ((lp & (1LL << 30)) == 0)) {
        self.SetVisible(!self.mVisible.load(std::memory_order_acquire));
        return 0;
    }

    if (self.mVisible.load(std::memory_order_acquire)) {
        if (msg == WM_KEYDOWN && wp == VK_ESCAPE && ((lp & (1LL << 30)) == 0)) {
            self.SetVisible(false);
            return 0;
        }
        if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        if (self.mInitialized.load(std::memory_order_acquire) && ImGui::GetCurrentContext() != nullptr) {
            ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
        }
        switch (msg) {
        case WM_INPUT: case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK: case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: case WM_KEYDOWN: case WM_KEYUP: case WM_CHAR:
        case WM_SYSKEYDOWN: case WM_SYSKEYUP:
            return 0;
        default:
            break;
        }
    }
    return self.mOrigWndProc ? CallWindowProcW(self.mOrigWndProc, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

void StandaloneOverlay::WaitFence(uint64_t val) noexcept {
    if (!mFence || val == 0ull || mFence->GetCompletedValue() >= val) return;
    if (mFenceEvent && SUCCEEDED(mFence->SetEventOnCompletion(val, mFenceEvent))) {
        WaitForSingleObject(mFenceEvent, 250u);
    }
}

bool StandaloneOverlay::EnsureWndProc(IDXGISwapChain* swapChain) noexcept {
    if (mOrigWndProc != nullptr && mHwnd != nullptr) return true;
    if (swapChain == nullptr) return false;
    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swapChain->GetDesc(&sd)) || sd.OutputWindow == nullptr) return false;
    mHwnd = sd.OutputWindow;
    mOrigWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(mHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HookWndProc))
    );
    return (mOrigWndProc != nullptr);
}

bool StandaloneOverlay::EnsureAllocators(IDXGISwapChain* swapChain) noexcept {
    if (!mDevice || !mRtvHeap || swapChain == nullptr) return false;
    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swapChain->GetDesc(&sd)) || sd.BufferCount == 0u) return false;
    const UINT nBuf = std::min<UINT>(sd.BufferCount, 8u);
    mLastHeight = sd.BufferDesc.Height;
    if (mFrames.size() == nBuf) return true;

    WaitFence(mFenceVal);
    mFrames.clear();
    mFrames.resize(nBuf);
    const UINT rtvStep = mDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0u; i < nBuf; ++i) {
        if (FAILED(mDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&mFrames[i].alloc)))) {
            mFrames.clear();
            return false;
        }
        mFrames[i].rtv = rh;
        rh.ptr += rtvStep;
    }
    return true;
}

bool StandaloneOverlay::EnsureDx12Init(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGISwapChain* swapChain) noexcept {
    if (mInitialized.load(std::memory_order_acquire)) return true;
    if (!device || !queue || !swapChain || !mHwnd) return false;

    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swapChain->GetDesc(&sd)) || sd.BufferCount == 0u) return false;

    mDevice = device;
    mQueue  = queue;
    DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> bb;
        if (SUCCEEDED(swapChain->GetBuffer(0u, IID_PPV_ARGS(&bb))) && bb) fmt = bb->GetDesc().Format;
    }

    D3D12_DESCRIPTOR_HEAP_DESC shd{};
    shd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; shd.NumDescriptors = 4u; shd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&shd, IID_PPV_ARGS(&mSrvHeap)))) return false;

    D3D12_DESCRIPTOR_HEAP_DESC rhd{};
    rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; rhd.NumDescriptors = 8u;
    if (FAILED(device->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&mRtvHeap)))) return false;

    if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&mFence)))) return false;
    mFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!mFenceEvent) return false;

    if (!EnsureAllocators(swapChain) || mFrames.empty()) return false;

    if (FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, mFrames[0].alloc.Get(), nullptr, IID_PPV_ARGS(&mCmdList)))) return false;
    mCmdList->Close();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    if (!ImGui_ImplWin32_Init(mHwnd)) {
        ImGui::DestroyContext();
        return false;
    }

    // ImGui 1.91+ requires ImGui_ImplDX12_InitInfo with explicit CommandQueue!
    // (Legacy 6-arg overload left InitInfo.CommandQueue == nullptr -> 0xC0000005 in ImGui_ImplDX12_CreateFontsTexture:434)
    ImGui_ImplDX12_InitInfo initInfo{};
    initInfo.Device            = device;
    initInfo.CommandQueue      = queue;
    initInfo.NumFramesInFlight = static_cast<int>(mFrames.size());
    initInfo.RTVFormat         = fmt;
    initInfo.DSVFormat         = DXGI_FORMAT_UNKNOWN;
    initInfo.SrvDescriptorHeap = mSrvHeap.Get();
    initInfo.LegacySingleSrvCpuDescriptor = mSrvHeap->GetCPUDescriptorHandleForHeapStart();
    initInfo.LegacySingleSrvGpuDescriptor = mSrvHeap->GetGPUDescriptorHandleForHeapStart();
    if (!ImGui_ImplDX12_Init(&initInfo)) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }

    mInitialized.store(true, std::memory_order_release);
    core::LogFormat("INFO", "[StandaloneOverlay] ImGui DX12 initialized cleanly (CommandQueue=%p, buffers=%zu, fmt=%u)",
                    static_cast<void*>(queue), mFrames.size(), static_cast<unsigned>(fmt));
    return true;
}

void StandaloneOverlay::RenderOnPresent(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGISwapChain* swapChain) noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!EnsureWndProc(swapChain)) return;
    if (!mVisible.load(std::memory_order_acquire)) return;
    if (!EnsureDx12Init(device, queue, swapChain)) return;
    if (!EnsureAllocators(swapChain) || mFrames.empty()) return;

    ClipCursor(nullptr);

    Microsoft::WRL::ComPtr<IDXGISwapChain3> sc3;
    UINT idx = 0u;
    if (SUCCEEDED(swapChain->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3) idx = sc3->GetCurrentBackBufferIndex();
    if (idx >= mFrames.size()) return;

    Microsoft::WRL::ComPtr<ID3D12Resource> bb;
    if (FAILED(swapChain->GetBuffer(idx, IID_PPV_ARGS(&bb))) || !bb) return;

    FrameCtx& f = mFrames[idx];
    WaitFence(f.fenceVal);
    mDevice->CreateRenderTargetView(bb.Get(), nullptr, f.rtv);

    const float targetScale = std::clamp(static_cast<float>(mLastHeight) / 1080.0f, 0.90f, 1.85f);
    if (std::fabs(targetScale - mAppliedScale) > 0.08f) {
        ImGui::GetIO().FontGlobalScale = targetScale;
        mAppliedScale = targetScale;
    }

    ImGui::GetIO().MouseDrawCursor = true;
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    ImGui::SetNextWindowSize(ImVec2(500.0f * targetScale, 460.0f * targetScale), ImGuiCond_FirstUseEver);
    bool open = true;
    if (ImGui::Begin("BedrockLOD  |  Far-Horizon LOD & Telemetry  [F9]", &open, ImGuiWindowFlags_NoCollapse)) {
        HorizonRenderer::Instance().DrawSettingsUi(&kStandaloneUiApi);
    }
    ImGui::End();
    if (!open) SetVisible(false);

    ImGui::Render();
    if (FAILED(f.alloc->Reset()) || FAILED(mCmdList->Reset(f.alloc.Get(), nullptr))) return;

    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = bb.Get(); b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT; b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    mCmdList->ResourceBarrier(1u, &b);
    mCmdList->OMSetRenderTargets(1u, &f.rtv, FALSE, nullptr);
    ID3D12DescriptorHeap* heaps[] = { mSrvHeap.Get() };
    mCmdList->SetDescriptorHeaps(1u, heaps);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), mCmdList.Get());
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    mCmdList->ResourceBarrier(1u, &b);

    if (SUCCEEDED(mCmdList->Close())) {
        ID3D12CommandList* lists[] = { mCmdList.Get() };
        mQueue->ExecuteCommandLists(1u, lists);
        const uint64_t nextV = ++mFenceVal;
        if (SUCCEEDED(mQueue->Signal(mFence.Get(), nextV))) f.fenceVal = nextV;
    }
}

void StandaloneOverlay::OnBeforeResize() noexcept {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mInitialized.load(std::memory_order_acquire)) return;
    WaitFence(mFenceVal);
}

void StandaloneOverlay::Shutdown(bool processTerminating) noexcept {
    if (processTerminating) {
        mVisible.store(false, std::memory_order_relaxed);
        mInitialized.store(false, std::memory_order_relaxed);
        return;
    }
    std::lock_guard<std::mutex> lock(mMutex);
    mVisible.store(false, std::memory_order_release);
    if (mHwnd && mOrigWndProc) {
        SetWindowLongPtrW(mHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(mOrigWndProc));
        mOrigWndProc = nullptr;
    }
    if (!mInitialized.exchange(false, std::memory_order_acq_rel)) return;
    WaitFence(mFenceVal);
    ImGui_ImplDX12_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    mFrames.clear(); mCmdList.Reset(); mFence.Reset();
    if (mFenceEvent) { CloseHandle(mFenceEvent); mFenceEvent = nullptr; }
    mRtvHeap.Reset(); mSrvHeap.Reset(); mQueue.Reset(); mDevice.Reset();
}

} // namespace bedrocklod::render
