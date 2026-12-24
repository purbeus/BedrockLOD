#pragma once

#include <filesystem>
#include <string>

namespace bedrocklod::bedrock {

struct ActiveWorldInfo {
    std::filesystem::path worldDir;
    std::string           worldKey;
    std::string           worldName;
    bool                  isLocalSave = false;
};

// Resolves the currently active local Minecraft Bedrock save directory (by checking recently
// locked/modified db/LOCK or db/MANIFEST-* under com.mojang/minecraftWorlds).
class WorldKeyResolver {
public:
    static ActiveWorldInfo DetectActiveLocalWorld() noexcept;
};

} // namespace bedrocklod::bedrock
