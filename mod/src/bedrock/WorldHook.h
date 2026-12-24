#pragma once

#include "bedrock/BedrockOffsets.h"
#include "interop/BedrockModInteropV1.h"

#include <atomic>
#include <cstdint>

namespace bedrocklod::bedrock {

// Standalone-only Bedrock camera, chunk, and block-change hooks (NEVER installed when VibrantPT is present!).
class WorldHook {
public:
    static WorldHook& Instance() noexcept;

    bool Install(const BedrockOffsets& offsets) noexcept;
    void Uninstall() noexcept;
    void OnPresentTick() noexcept;
    [[nodiscard]] bool IsInstalled() const noexcept { return mInstalled.load(std::memory_order_acquire); }

private:
    WorldHook() = default;
    std::atomic<bool> mInstalled{ false };
};

} // namespace bedrocklod::bedrock
