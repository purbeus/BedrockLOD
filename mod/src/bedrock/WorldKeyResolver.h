#pragma once

#include <filesystem>
#include <string>

namespace bedrocklod::bedrock {

struct ActiveWorldInfo {
    std::filesystem::path worldDir;
    std::string           worldKey;
    std::string           worldName;
    bool                  isLocalSave = false;
    bool                  isLocked    = false;
};

// Resolves the currently active local Minecraft Bedrock save directory by checking
// read-only exclusive open on db/LOCK (AppContainer-safe) and max mtime across level.dat / db/*.
class WorldKeyResolver {
public:
    static ActiveWorldInfo DetectActiveLocalWorld() noexcept;
};

} // namespace bedrocklod::bedrock
