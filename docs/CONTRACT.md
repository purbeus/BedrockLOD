# BedrockLOD C++/HLSL & Cross-Mod Interop Contract

## 1. Automated ABI Enforcement (`tools/check_abi.py`)

Verified automatically in `mod/xmake.lua` before every build:
- **`LodQuad`**: `12 bytes` (`3 × uint32_t`) — `LodTypes.h` ↔ `mod/shaders/lod_common.hlsli`.
- **`LodFrameCBData`**: `256 bytes` (`16-byte` aligned) — `HorizonRenderer.h` ↔ `LodFrameCB` (`b0`) in `mod/shaders/lod_common.hlsli`.
- **`BedrockModInteropV1.h`**: Byte-for-byte identical between `VibrantPT/mod/src/interop/BedrockModInteropV1.h` and `BedrockLOD/mod/src/interop/BedrockModInteropV1.h`.

## 2. `BedrockModInteropV1` ABI (`BEDROCK_MOD_INTEROP_ABI_V1 = 1`)

- Host Export: `extern "C" __declspec(dllexport) const VibrantPtInteropHostV1* VibrantPT_QueryInteropV1(uint32_t requestedAbiVersion)`
- Resource State Contract on `RecordLodPasses` Return:
  - `out->lodColor`: `R11G11B10_FLOAT` (`LowVram4GB`) or `R16G16B16A16_FLOAT` (`Desktop`), linear HDR at `0.20x` VibrantPT pre-exposure scale, guaranteed in `D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE`.
  - `out->lodLinearDepth`: `R32_FLOAT` linear camera distance in blocks (`0.0f` = no LOD hit), guaranteed in `D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE`.
- Cross-DLL ImGui Safety: `OnDrawImGuiSection(void* userData, const BedrockLodUiApiV1* ui)` emits UI controls through pure-C function pointers backed by `VibrantPT`'s single ImGui DX12 context — zero cross-DLL CRT allocator or `ImGuiContext` sharing.

## 3. Retail Bedrock `1.26.7101.0` (`6B1C57C1_149EE000`) Safety Invariants

- All memory probes wrapped with `VirtualQuery` (`IsReadableUserMemory`) + SEH (`__try/__except`) with `g_BedrockLodSehProbeDepth` VEH bypass.
- Zero `db/LOCK` touches in `BedrockLevelDbReader` (strictly `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`).
- All runtime writes strictly confined to AppContainer-writable `BedrockRuntime\logs\` and `BedrockRuntime\lod_cache\`.
- Immortal heap singletons + `RtlDllShutdownInProgress` teardown guard for clean Alt+F4 exits.
