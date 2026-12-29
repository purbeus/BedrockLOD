#pragma once

#include <atomic>

namespace bedrocklod::d3d12 {

// Standalone-only passive D3D12 hook supporting BOTH:
//   - Vibrant Visuals deferred mode (CMD[70] deferredHdr R11G11B10_FLOAT + 3-MRT G-Buffer opaque depth)
//   - Simple & Fancy forward modes (primary SceneColor RTV + SceneDepth D24S8/D32F before hand/HUD)
// Plus SwapChain::Present F9 ImGui overlay & XInput gamepad chord (LB+RB+Start/Back).
// NEVER installed when VibrantPT is present!
class StandaloneD3D12Hook {
public:
    static StandaloneD3D12Hook& Instance() noexcept;

    bool Install() noexcept;
    void Uninstall() noexcept;
    void ResetTargets() noexcept;
    [[nodiscard]] bool IsInstalled() const noexcept { return mInstalled.load(std::memory_order_acquire); }

private:
    StandaloneD3D12Hook() = default;
    std::atomic<bool> mInstalled{ false };
};

} // namespace bedrocklod::d3d12
