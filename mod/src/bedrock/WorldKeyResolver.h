#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace bedrocklod::bedrock {

struct ActiveWorldInfo {
    std::filesystem::path worldDir;
    std::string           worldKey;
    std::string           worldName;
    std::string           detectMethod;
    uint64_t              lastWriteTicks = 0ull;
    bool                  isLocalSave    = false;
    bool                  isLocked       = false;
};

// Resolves the currently active local Minecraft Bedrock save directory using multi-signal OS lock
// probes (db/LOCK exclusive RW, LockFileEx byte-range, active db/*.log WAL write-share) plus an
// in-world-only mtime recency fallback (never latched on the main menu).
class WorldKeyResolver {
public:
    static void CaptureMenuBaseline() noexcept;
    static ActiveWorldInfo DetectActiveLocalWorld(
        bool        allowInWorldFallback = false,
        const char* expectedLevelName    = nullptr
    ) noexcept;
};

} // namespace bedrocklod::bedrock
