#include "render/StandaloneOverlay.h"
#include "render/HorizonRenderer.h"

#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"

#include <algorithm>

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

const BedrockLodUiApiV1 kStandaloneUiApi{
    sizeof(BedrockLodUiApiV1), BEDROCK_MOD_INTEROP_ABI_V1,
    &UiText, &UiTextColored, &UiTextDisabled, &UiSeparator, &UiSameLine, &UiProgressBar,
    &UiCheckbox, &UiSliderInt, &UiSliderFloat, &UiCombo, &UiButton
};

} // namespace

StandaloneOverlay& StandaloneOverlay::Instance() noexcept {
    static StandaloneOverlay* sInst = new StandaloneOverlay();
    return *sInst;
}

LRESULT CALLBACK StandaloneOverlay::HookWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto& self = Instance();
    if (msg == WM_KEYDOWN && wp == VK_F9 && ((lp & (1LL << 30)) == 0)) {
        self.mVisible.store(!self.mVisible.load(std::memory_order_acquire), std::memory_order_release);
        return 0;
    }
    if (self.mVisible.load(std::memory_order_acquire)) {
        if (msg == WM_KEYDOWN && wp == VK_ESCAPE && ((lp & (1LL << 30)) == 0)) {
            self.mVisible.store(false, std::memory_order_release);
            return 0;
        }
        if (ImGui::GetCurrentContext() != nullptr) {
            ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
        }
        switch (msg) {
        case WM_INPUT: case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MOUSEWHEEL: case WM_KEYDOWN: case WM_KEYUP: case WM_CHAR:
            return 0;
        default: break;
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

bool StandaloneOverlay::EnsureInit(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGISwapChain* swapChain) noexcept {
    if (mOrigWndProc == nullptr && swapChain != nullptr) {
        DXGI_SWAP_CHAIN_DESC sd{};
        if (SUCCEEDED(swapChain->GetDesc(&sd)) && sd.OutputWindow != nullptr) {
            mHwnd = sd.OutputWindow;
            mOrigWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(mHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HookWndProc)));
        }
    }
    if (!mVisible.load(std::memory_order_relaxed)) return false;
    if (mInitialized) return true;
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

    const UINT nBuf = std::min<UINT>(sd.BufferCount, 8u);
    mFrames.resize(nBuf);
    const UINT rtvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0u; i < nBuf; ++i) {
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&mFrames[i].alloc)))) return false;
        mFrames[i].rtv = rh;
        rh.ptr += rtvStep;
    }
    if (FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, mFrames[0].alloc.Get(), nullptr, IID_PPV_ARGS(&mCmdList)))) return false;
    mCmdList->Close();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    ImGui_ImplWin32_Init(mHwnd);
    ImGui_ImplDX12_Init(device, static_cast<int>(nBuf), fmt, mSrvHeap.Get(),
                        mSrvHeap->GetCPUDescriptorHandleForHeapStart(),
                        mSrvHeap->GetGPUDescriptorHandleForHeapStart());
    mInitialized = true;
    return true;
}

void StandaloneOverlay::RenderOnPresent(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGISwapChain* swapChain) noexcept {
    if (!EnsureInit(device, queue, swapChain)) return;

    Microsoft::WRL::ComPtr<IDXGISwapChain3> sc3;
    UINT idx = 0u;
    if (SUCCEEDED(swapChain->QueryInterface(IID_PPV_ARGS(&sc3)))) idx = sc3->GetCurrentBackBufferIndex();
    if (idx >= mFrames.size()) return;

    Microsoft::WRL::ComPtr<ID3D12Resource> bb;
    if (FAILED(swapChain->GetBuffer(idx, IID_PPV_ARGS(&bb))) || !bb) return;

    FrameCtx& f = mFrames[idx];
    WaitFence(f.fenceVal);
    mDevice->CreateRenderTargetView(bb.Get(), nullptr, f.rtv);

    ImGui::GetIO().MouseDrawCursor = true;
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    ImGui::SetNextWindowSize(ImVec2(480.0f, 440.0f), ImGuiCond_FirstUseEver);
    bool open = true;
    if (ImGui::Begin("BedrockLOD  |  Far-Horizon LOD & Telemetry  [F9]", &open, ImGuiWindowFlags_NoCollapse)) {
        HorizonRenderer::Instance().DrawSettingsUi(&kStandaloneUiApi);
    }
    ImGui::End();
    if (!open) mVisible.store(false, std::memory_order_release);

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
    if (!mInitialized) return;
    WaitFence(mFenceVal);
}

void StandaloneOverlay::Shutdown(bool processTerminating) noexcept {
    if (processTerminating) { mVisible.store(false); mInitialized = false; return; }
    mVisible.store(false);
    if (mHwnd && mOrigWndProc) {
        SetWindowLongPtrW(mHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(mOrigWndProc));
        mOrigWndProc = nullptr;
    }
    if (!mInitialized) return;
    WaitFence(mFenceVal);
    ImGui_ImplDX12_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    mFrames.clear(); mCmdList.Reset(); mFence.Reset();
    if (mFenceEvent) { CloseHandle(mFenceEvent); mFenceEvent = nullptr; }
    mRtvHeap.Reset(); mSrvHeap.Reset(); mQueue.Reset(); mDevice.Reset();
    mInitialized = false;
}

} // namespace bedrocklod::render
