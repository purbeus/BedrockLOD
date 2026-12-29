#include "bedrock/BedrockOffsets.h"
#include "core/LogDir.h"
#include "core/Logger.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace bedrocklod::bedrock {
namespace {

std::string ReadAllText(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) return {};
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

std::string ExtractBraceBlock(const std::string& s, size_t openPos) {
    if (openPos >= s.size() || s[openPos] != '{') return {};
    int depth = 0;
    bool inStr = false;
    for (size_t i = openPos; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '"' && (i == 0u || s[i - 1u] != '\\')) { inStr = !inStr; continue; }
        if (inStr) continue;
        if (c == '{') ++depth;
        else if (c == '}') {
            --depth;
            if (depth == 0) return s.substr(openPos, i - openPos + 1u);
        }
    }
    return {};
}

void ParseRvaMap(const std::string& obj, std::unordered_map<std::string, uint64_t>& out) {
    size_t i = 0u;
    auto skipWs = [&]() { while (i < obj.size() && (obj[i] == ' ' || obj[i] == '\t' || obj[i] == '\r' || obj[i] == '\n')) ++i; };
    auto readStr = [&]() -> std::string {
        skipWs();
        if (i >= obj.size() || obj[i] != '"') return {};
        ++i;
        std::string res;
        while (i < obj.size() && obj[i] != '"') {
            if (obj[i] == '\\' && i + 1u < obj.size()) ++i;
            res.push_back(obj[i++]);
        }
        if (i < obj.size() && obj[i] == '"') ++i;
        return res;
    };
    while (i < obj.size()) {
        skipWs();
        if (i < obj.size() && obj[i] == '"') {
            std::string k = readStr();
            skipWs();
            if (i < obj.size() && obj[i] == ':') {
                ++i;
                std::string v = readStr();
                if (!k.empty() && !v.empty()) {
                    const uint64_t rva = std::strtoull(v.c_str(), nullptr, 0);
                    if (rva > 0ull) out[k] = rva;
                }
            }
        }
        ++i;
    }
}

void ParseStructIntMap(const std::string& obj, std::unordered_map<std::string, uint32_t>& out) {
    size_t i = 0u;
    auto skipWs = [&]() { while (i < obj.size() && (obj[i] == ' ' || obj[i] == '\t' || obj[i] == '\r' || obj[i] == '\n')) ++i; };
    auto readStr = [&]() -> std::string {
        skipWs();
        if (i >= obj.size() || obj[i] != '"') return {};
        ++i;
        std::string res;
        while (i < obj.size() && obj[i] != '"') {
            if (obj[i] == '\\' && i + 1u < obj.size()) ++i;
            res.push_back(obj[i++]);
        }
        if (i < obj.size() && obj[i] == '"') ++i;
        return res;
    };
    while (i < obj.size()) {
        skipWs();
        if (i < obj.size() && obj[i] == '"') {
            std::string k = readStr();
            skipWs();
            if (i < obj.size() && obj[i] == ':') {
                ++i;
                skipWs();
                if (i < obj.size() && obj[i] == '"') {
                    std::string v = readStr();
                    if (!k.empty() && !v.empty()) out[k] = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 0));
                } else if (i < obj.size() && (obj[i] >= '0' && obj[i] <= '9')) {
                    char* endP = nullptr;
                    const unsigned long val = std::strtoul(obj.c_str() + i, &endP, 0);
                    if (!k.empty() && endP != nullptr && endP > obj.c_str() + i) {
                        out[k] = static_cast<uint32_t>(val);
                        i = static_cast<size_t>(endP - obj.c_str());
                        continue;
                    }
                }
            }
        }
        ++i;
    }
}

void ApplyStructsBlock(const std::string& structsObj, BedrockStructOffsets& st) noexcept {
    auto parseSub = [&](const char* name, auto&& fn) {
        const std::string needle = std::string("\"") + name + "\"";
        const size_t p = structsObj.find(needle);
        if (p == std::string::npos) return;
        const size_t b = structsObj.find('{', p + needle.size());
        if (b == std::string::npos) return;
        std::unordered_map<std::string, uint32_t> kv;
        ParseStructIntMap(ExtractBraceBlock(structsObj, b), kv);
        auto get = [&](const char* k, uint32_t& dst) {
            if (auto it = kv.find(k); it != kv.end()) dst = it->second;
        };
        fn(get);
    };
    parseSub("LevelRendererCamera", [&](auto& get) {
        get("mCameraPos", st.lrcCameraPos);
        get("mWorldSpaceCamera", st.lrcWorldSpaceCamera);
        get("mDimension", st.lrcDimension);
    });
    parseSub("ViewRenderData", [&](auto& get) {
        get("mCameraPos", st.vrdCameraPos);
        get("mIsShadowPass", st.vrdIsShadowPass);
    });
    parseSub("mce::Camera", [&](auto& get) {
        get("viewMatrixStack", st.camViewMatrixStack);
        get("projectionMatrixStack", st.camProjMatrixStack);
        get("mPosition", st.camPosition);
        get("mAspectRatio", st.camAspectRatio);
        get("mFov", st.camFov);
        get("mZNear", st.camZNear);
        get("mZFar", st.camZFar);
    });
    parseSub("Dimension", [&](auto& get) {
        get("mLevel", st.dimLevel);
        get("mChunkSource", st.dimChunkSource);
        get("mWeather", st.dimWeather);
        get("getDimensionId_vidx", st.dimGetDimIdVidx);
    });
    parseSub("Weather", [&](auto& get) {
        get("mRainLevel", st.weatherRainLevel);
        get("mLightningLevel", st.weatherLightning);
    });
    parseSub("RenderChunkBuilder", [&](auto& get) {
        get("mLocalSource", st.rcbLocalSource);
    });
    parseSub("RenderChunkGeometry", [&](auto& get) {
        get("mPosition", st.rcgPosition);
    });
    parseSub("ChunkSource", [&](auto& get) {
        get("getExistingChunk_vidx", st.csGetExistingChunkVidx);
    });
    parseSub("LevelChunk", [&](auto& get) {
        get("mMin", st.lcMin);
        get("mMax", st.lcMax);
        get("mSubChunks", st.lcSubChunks);
        get("mSubChunkSize", st.lcSubChunkSize);
    });
    parseSub("SubChunk", [&](auto& get) {
        get("mBlocksReadPtr", st.subBlocksReadPtr);
    });
    parseSub("SubChunkStorage", [&](auto& get) {
        get("getElement_vidx", st.storageGetElementVidx);
    });
    parseSub("Block", [&](auto& get) {
        get("mBlockType", st.blockType);
    });
    parseSub("BlockType", [&](auto& get) {
        get("mNameInfo", st.blockTypeNameInfo);
        get("mFullNameOffset", st.blockTypeFullNameOff);
    });
    parseSub("Level", [&](auto& get) {
        get("getTime_vidx", st.levelGetTimeVidx);
    });
}

} // namespace

bool BedrockOffsets::Load(const std::filesystem::path& modDir) noexcept {
    HMODULE host = ::GetModuleHandleW(nullptr);
    if (host == nullptr) return false;
    mModuleBase = reinterpret_cast<uintptr_t>(host);

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(host);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const uint8_t*>(host) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    uint64_t textRvaStart = 0ull, textRvaEnd = 0ull;
    for (WORD i = 0u; i < nt->FileHeader.NumberOfSections; ++i) {
        if (std::memcmp(sec[i].Name, ".text", 5u) == 0) {
            textRvaStart = sec[i].VirtualAddress;
            const uint64_t sz = (sec[i].Misc.VirtualSize > 0u) ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
            textRvaEnd = textRvaStart + sz;
            break;
        }
    }
    if (textRvaEnd <= textRvaStart) return false;

    char peBuf[32]{};
    std::snprintf(peBuf, sizeof(peBuf), "%08X_%08X",
        static_cast<unsigned>(nt->FileHeader.TimeDateStamp),
        static_cast<unsigned>(nt->OptionalHeader.SizeOfImage));
    mPeKey = peBuf;

    auto tryJson = [&](const std::filesystem::path& jp) -> bool {
        const std::string txt = ReadAllText(jp);
        if (txt.empty()) return false;
        const size_t kp = txt.find("\"" + mPeKey + "\"");
        if (kp == std::string::npos) return false;
        const size_t kb = txt.find('{', kp);
        if (kb == std::string::npos) return false;
        const std::string blk = ExtractBraceBlock(txt, kb);
        const size_t rp = blk.find("\"rvas\"");
        const size_t rb = (rp != std::string::npos) ? blk.find('{', rp) : std::string::npos;
        if (rb == std::string::npos) return false;
        std::unordered_map<std::string, uint64_t> parsed;
        ParseRvaMap(ExtractBraceBlock(blk, rb), parsed);
        mRvas.clear();
        for (const auto& [k, rva] : parsed) {
            if (rva >= textRvaStart && rva < textRvaEnd) {
                mRvas[k] = rva;
            }
        }
        mStructs = BedrockStructOffsets{};
        const size_t sp = blk.find("\"structs\"");
        const size_t sb = (sp != std::string::npos) ? blk.find('{', sp) : std::string::npos;
        if (sb != std::string::npos) {
            ApplyStructsBlock(ExtractBraceBlock(blk, sb), mStructs);
        }
        return !mRvas.empty();
    };

    const bool ok = tryJson(modDir / L"offsets.json") ||
                    tryJson(core::GetLogDir() / L"offsets_cache.json");
    mVerified = ok && (mRvas.find("LevelRendererCamera::$render") != mRvas.end());
    core::LogFormat("INFO", "[BedrockOffsets] PE=%s verified=%d rvas=%zu", mPeKey.c_str(), mVerified ? 1 : 0, mRvas.size());
    return mVerified;
}

uintptr_t BedrockOffsets::ResolveVA(const char* symbolName) const noexcept {
    if (symbolName == nullptr || mModuleBase == 0u) return 0u;
    auto it = mRvas.find(symbolName);
    if (it == mRvas.end() || it->second == 0ull) return 0u;
    return mModuleBase + static_cast<uintptr_t>(it->second);
}

} // namespace bedrocklod::bedrock
