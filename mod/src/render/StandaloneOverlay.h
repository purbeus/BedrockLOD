#pragma once

#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <mutex>
#include <vector>
#include <Windows.h>
#include <wrl/client.h>

namespace bedrocklod::render {

// Standalone-only F9 ImGui overlay (ONLY active when VibrantPT is absent).
class StandaloneOverlay {
public:
    static StandaloneOverlay& Instance() noexcept;

    void RenderOnPresent(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGISwapChain* swapChain) noexcept;
    void OnBeforeResize() noexcept;
    void Shutdown(bool processTerminating) noexcept;
    [[nodiscard]] bool IsVisible() const noexcept { return mVisible.load(std::memory_order_relaxed); }

private:
    StandaloneOverlay() = default;
    static LRESULT CALLBACK HookWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool EnsureWndProc(IDXGISwapChain* swapChain) noexcept;
    bool EnsureDx12Init(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGISwapChain* swapChain) noexcept;
    bool EnsureAllocators(IDXGISwapChain* swapChain) noexcept;
    void WaitFence(uint64_t val) noexcept;
    void SetVisible(bool visible) noexcept;

    struct FrameCtx {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
        uint64_t fenceVal = 0ull;
    };

    std::mutex                                        mMutex;
    Microsoft::WRL::ComPtr<ID3D12Device>              mDevice;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue>        mQueue;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>      mSrvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>      mRtvHeap;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> mCmdList;
    Microsoft::WRL::ComPtr<ID3D12Fence>               mFence;
    HANDLE                                            mFenceEvent   = nullptr;
    uint64_t                                          mFenceVal     = 0ull;
    std::vector<FrameCtx>                             mFrames;
    uint32_t                                          mLastHeight   = 1080u;
    float                                             mAppliedScale = 0.0f;
    HWND                                              mHwnd         = nullptr;
    WNDPROC                                           mOrigWndProc  = nullptr;
    int                                               mAddedCursorShows = 0;
    std::atomic<bool>                                 mInitialized{ false };
    std::atomic<bool>                                 mVisible{ false };
};

} // namespace bedrocklod::render
